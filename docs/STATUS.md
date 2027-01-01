# Current Status

This is a compact implementation snapshot for agents, not a changelog. Use
`git log` for history, `docs/ARCHITECTURE.md` for the document map, and the
linked feature documents for rationale and rollout plans.

## Snapshot and Validation

### Networking

- `make_initfs` explicitly depends on the packed `net_stack.wap`, so net-stack
  changes rebuild the initfs payload that boot actually executes.
- `net-stack` uses a dedicated virtio-net reply endpoint. RX delivery drains
  notification-reported queued frames immediately, while empty polls are paced
  at a 12 ms timer cadence to avoid a request/reply busy loop.
- When its coroutine runtime has no runnable work, net-stack now blocks on a
  select set covering its public, control, and driver-reply endpoints. The
  service pump invokes this idle wait on the process's main stack (never a
  suspended coroutine stack), with a bounded timeout so lwIP timers and RX
  polling continue to advance. The native-driver ABI exposes the corresponding
  select hooks; the kernel build explicitly depends on that ABI header so a
  header change cannot leave `native_driver.o` stale.
- `virtio-net` takes its device identity solely from the startup args written
  by the device manager (`pci= vendor= device= io= irq=`). The driver carries
  no PCI config-space scan; a spawn without a valid identity fails immediately
  with `WASMOS_ERR_DRIVER_NO_DEVICE_IDENTITY` rather than binding to a device
  it found itself.
- virtio-net is supervised (`virtio_net@pci:<function>`, `restart=on-failure`)
  and registers its `net.ifc` instance as its PCI function's bdf. net-stack
  keeps `eth0` across the restart -- addresses and sockets carry over -- and
  rebinds it to the successor: a guest listener opened before `svc kill`
  accepts and echoes a connection made after it
  (`tests/test_net_stack_driver_restart_e2e.py`, MSI-X and `vectors=0` INTx).
  On INTx the successor asks pci-bus to arm its function before transmitting.
- virtio-net's boot data-path marker (`[virtio-net] irq rx=`) names the
  first frame received once a device interrupt has been dispatched with it in
  hand, whether or not net-stack has already subscribed to RX
  (`tests/test_virtio_net_e2e.py`; the late-reply case is forced with a QEMU
  `filter-buffer`). Every MSI event services all three sources because the
  event's `arg0` is the kernel's global vector slot, not the table entry
  (#1098).
- `virtio-net` now publishes `net.ifc` and reports link changes with
  `NETDRV_IPC_LINK_NOTIFY`. `net-stack` discovers NICs only through class
  enumeration and events, which carry the class instance a restarted driver
  is matched by; the `virtio.net` name lookup is gone.
- A `NETDRV_IPC_LINK_NOTIFY` updates the existing lwIP `netif` in place
  (`netif_set_link_up`/`_down`) and emits an observable `[net-stack] link
  up|down` line; it never re-registers or rebinds the interface. The test
  framework can drive this end-to-end with `QemuSession.set_link()` (QEMU
  monitor `set_link`, requires `enable_monitor`); `test_net_stack_link_notify_e2e`
  toggles the link down/up and asserts the same instance survives without a
  re-register or bring-up banner.
- The current binding lifecycle is explicit: discovered → buffers granted →
  link queried → netif up. A bounded four-frame TX queue prevents a single
  driver request from making lwIP output fail immediately.
- Interface storage is a fixed eight-slot table; each slot owns its stable
  lwIP `netif` object and provider identity rather than sharing a global netif.
- UDP ring records now include IPv4 address/port metadata. Bound UDP sockets
  can provide a destination record for unconnected sendto-style transmission;
  received records retain their source endpoint.
- `xfer_buffer_read`/`xfer_buffer_write` validate the byte range
  (`xfer_buffer_check_copy_range`): the guest's i32 offset
  and length as passed, the end computed in 64 bits, checked after the buffer
  lookup and access right, so no offset wraps the bound (`tests/test_xfer_map_alias.py`).
- `xfer_buffer_unmap` detaches the window: a write through the
  old offset stays in the guest's own memory (`tests/test_xfer_map_alias.py`,
  `test_d`). WARP republishes the window's range into the ring-3 root
  (`warp_ring3_sync_user_range`), because whole-window publication is
  incremental and never revisits pages it already mapped.
- A buffer window lives only as long as the authority it was mapped under
  (docs/architecture/12, "CPU windows"). Every window holds a frame reference
  (`xfer_buffer_cpu_pin`), and release, ownership transfer,
  unborrow and context teardown call the runtime's revoke hook
  (`wasm_xfer_windows_revoked`). The hook detaches every window that lost its
  authority, in any process, before that reference is dropped
  (`tests/test_xfer_map_alias.py`, `test_e`, #440).
  WARP records each window's kernel slot VA, ring-3 VA and user root at map
  time, so another process can detach it.
- A borrower maps the buffer behind its borrow with `xfer_buffer_map_borrow`
  (read-only, or read/write within the borrow's rights), and
  the same revoke hook detaches it on unborrow, release, and the owner's exit
  (`tests/test_xfer_borrow.py`, two instances of `examples/c/xfer_borrow`).
  A read-only window stays read-only without costing the kernel: host calls
  cannot write into it. Every `out` range declares its extent in
  `abi/hostcalls.yaml`, and the generated dispatch refuses an overlapping one
  before the body runs. With that guard disabled, the test panics the kernel.
- Native services' borrowed mappings (`xfer_buffer_map_borrowed`, every surface
  gfx_compositor composites) pin the buffer's frames and are detached by the
  same revoke hook. A revoke swaps zeroed frames in under the mapping, because a
  ring-0 service must not fault on a pointer it still holds. A surface an app
  releases without detaching no longer stays on screen
  (`tests/test_native_borrow_revoke.py`, `examples/c/surface_revoke`, #446).
- A borrow-side DMA mapping (`dma_map_borrow`) holds its own reference on every
  frame its range touches (docs/architecture/12, "Deterministic teardown").
  An unborrow is refused with `DMA_MAPPED` while the borrow or any reborrow
  below it is mapped. Owner release and owner exit are never refused: the
  mapped frames outlive the owner and the mapper's unmap frees them
  (`xfer_buffer_dma_orphaned_pages()` counts them meanwhile). A dead mapper's
  frames are freed only after `pci_quiesce_context` stopped its PCI function;
  otherwise they stay allocated (`TODO(#785)`). Mappings carry a generation, so
  a stale handle cannot unmap a newer mapping of the same borrow
  (`test_xfer_buffer_object`, `test_process_lifecycle` reap order; #850, PR #1052).
- `xfer_buffer_read` / `xfer_buffer_write` and the library loader's copy out of
  a transfer buffer hold a reference on every frame their range touches for
  the duration of the copy (`xfer_buffer_copy_out` / `xfer_buffer_copy_in`,
  docs/architecture/12, "Copies"); a release or an owner exit on another CPU
  frees the frames at the copy's end, and a page that cannot take a reference
  refuses the copy with `FRAME_REFS` (`test_xfer_buffer_object`, #848).
  The console ring (#949) still reaches transfer-buffer frames without a
  reference.
- The process manager reaches a transfer buffer a request names (service and
  class registration, class lookup/subscribe/unregister, name subscribe,
  broker and exec-handler registration, spawn caps v2, spawn by path, module
  metadata) only through `pm_client_buffer_read` / `pm_client_buffer_write`
  (`process_manager_client_buffer.c`): copies on the same core, with the
  client's own authority, bounded by the buffer's own size and holding its
  frames for the copy. A class lookup writes at most what the buffer holds and
  still replies with the total. Descriptors are copied before they are
  validated, so the registries act on what PM checked
  (`test_pm_client_buffers`, #852). Whether these requests should also need a
  lend to PM is #1071.
- The socket TX/RX rings are now the zero-copy data plane the design intended
  (docs/architecture/22): a WASM app overlays its own ring xfer-buffers into
  linear memory with the new `xfer_buffer_map`/`xfer_buffer_unmap` hostcalls
  (wired in WARP's ring-3 dispatch + the AOT stub table) and drives them with
  `ringbuf.h` in place, instead of copy-based `xfer_buffer_read/write` poking.
  The overlay is a mapping only: the xfer-buffer's owner frees the backing, never
  the overlay. On WARP the mapped overlay holds a phys refcount (`pfa_pin_pages`
  at `xfer_buffer_map`, released at `xfer_buffer_unmap`) so that if a process
  exits or **traps** with the overlay still mapped, the linear-memory slot
  decommit's page free is a harmless refcount decrement rather than a double-free
  against the owner's later release/reap (previously this crashed the kernel with
  a `pfa double-free` when e.g. `curl` trapped mid-connect). This mirrors the
  existing region-overlay pin. The shared `wasmos_net_tcp_connect/send/recv/close` helper
  (`wasmos/net.h`) implements a TCP stream socket on top; `examples/c/net_tcp_echo`
  runs on it (validated by `test_net_stack_tcp_echo_e2e`).
- net-stack drives stream sockets through lwIP's `altcp` layer (`LWIP_ALTCP`)
  rather than raw `tcp_*`, so plaintext TCP (`altcp_tcp`) and TLS (`altcp_tls`)
  share one code path.
- Native services have a real growable heap: the `driver_api` exposes
  `vm_map`/`vm_unmap` (anonymous kernel pages returned as higher-half pointers,
  usable directly since native services run supervisor), and
  `src/libsys/native/heap_native.c` layers a slab allocator (size-class slabs +
  per-mapping large allocations) providing standard `malloc/free/calloc/realloc`.
  Each native service links its own copy (per-service state, single-threaded).
  This exists because the only libc malloc is WASM-specific and the kernel slab
  (`kmem`) is small-object-only (<=128 B). `heap_corruption_detected` logs and
  `proc_exit`s. (ABI bumped 11->12.) Reap reclamation of heap pages is a TODO
  (native services are long-lived).
- TLS client (milestone C): net-stack embeds mbedTLS 3.6 (freestanding
  config in `src/services/net_stack/net_stack_mbedtls_config.h`; `mbedtls_calloc/free`
  are bound at compile time via the `MBEDTLS_PLATFORM_*_MACRO` forms to the native
  slab allocator so the TLS heap grows on demand — the full Mozilla CA bundle
  (119 certs, ~180 KB PEM) parses fine. The macro forms are load-bearing: they
  also make lwIP's `altcp_tls` layer skip its `mbedtls_platform_set_calloc_free`
  override, which would otherwise redirect all mbedTLS allocation into lwIP's
  fixed `MEM_SIZE` (64 KiB) heap and fail the bundle parse after ~20 certs with
  `X509_ALLOC_FAILED`. Entropy comes from the `hrng` pool via
  `mbedtls_hardware_poll`) behind lwIP's `altcp_tls`. A stream socket opened with `NET_SOCKET_OPEN_FLAG_TLS`
  is created with `altcp_tls_new`; the socket send/recv/close path is otherwise
  unchanged. `wasmos_net_tls_connect(..., sni)` (libc `wasmos/net.h`) and
  `curl https://` use it. This is a TLS 1.2 ECDHE handshake with **full server
  certificate chain + hostname verification** (`ALTCP_MBEDTLS_AUTHMODE =
  MBEDTLS_SSL_VERIFY_REQUIRED`):
  - **Trust store.** net-stack loads a PEM CA bundle from
    `/boot/system/net/certificates/ca-certs.pem` at startup via an async FS read
    (mirroring the interfaces loader), keeps it in a heap buffer for the process
    life, and builds the shared client config with it
    (`altcp_tls_create_config_client(ca_bytes, ca_len)`). PEM input is passed
    NUL-terminated with `ca_len = bytes + 1` (mbedTLS PEM requirement;
    `MBEDTLS_PEM_PARSE_C`/`MBEDTLS_BASE64_C` are enabled for this). If the file is
    missing/unreadable the config is never built and TLS opens fail — there is no
    silent fall back to no-verify (`[net-stack] tls: no CA trust store`).
  - **Hostname.** The client passes the server hostname (or IP literal) in a new
    `sni[256]`/`sni_len` field of `net_socket_open_descriptor_v1_t`; net-stack calls
    `mbedtls_ssl_set_hostname()` on the TLS pcb before the handshake so the server
    certificate CN/SAN is checked (and SNI is sent). A TLS open with no SNI is
    refused (verification without a name would be a MITM hole).
  - **Real trust bundle.** With `WASMOS_TLS_CA_BUNDLE_FETCH` (default `y`) the
    build runs `scripts/fetch_ca_certs.py`, which downloads a dated curl.se Mozilla
    CA bundle pinned by URL and SHA-256 (cached once per checkout in
    `.cache/ca-certs`), and the ESP assembly installs it at the guest path above.
    With the option off the build stays offline and installs
    `scripts/system/net/certificates/ca-certs.pem` when present, else an empty
    placeholder.
  - Certificate **date validity is not checked** (`MBEDTLS_HAVE_TIME`/`HAVE_TIME_DATE`
    stay off — no RTC is wired to mbedTLS yet); wiring RTC time is a follow-up.
    Large TLS transfers can also still stall on RX-ring backpressure (the app must
    drain fast enough) — RX-ring flow-control hardening is a separate follow-up.
  Validated hermetically by `test_net_stack_https_verify_e2e` (positive: a CA-signed
  server with `SAN=IP:10.0.2.2` verifies and the body is fetched; negative: a rogue
  self-signed server is rejected and no body is printed) and by the verifying
  `test_net_stack_https_e2e`. The lwIP 2.2.1 mbedTLS glue is a 2.x-era subtree bridged
  to 3.6 without editing `libs/` (shim headers + a force-included compat header under
  `src/services/net_stack/`).
- `/system/utils/curl` (`curl <host>[:port][/path] [-o <file>]`) is a minimal
  HTTP/1.0 GET client on that helper: it resolves the host (DNS, or an IPv4
  literal directly), fetches the URL, strips the response headers, and writes the
  body to stdout or a file (libc `open`/`write`). `test_net_stack_curl_e2e`
  exercises both against a local HTTP server reached via the SLIRP gateway.
  Note: guest-to-guest requests (an in-guest HTTP server) need `LWIP_NETIF_LOOPBACK`
  and net-stack loopback polling — a follow-up.
- Interface addressing is declarative: net-stack reads
  `/boot/system/net/interfaces` (a minimal `/etc/network/interfaces` subset,
  `iface <name> inet <dhcp|static>`) when the interface comes up. DHCP is
  enabled (`LWIP_DHCP`); static applies `netif_set_addr`, dhcp calls
  `dhcp_start`. Policy is strict: a missing/unreadable file or a DHCP no-lease
  leaves the interface link-up but unconfigured (bounded retry absorbs the
  storage-mount delay). The `... ready` banner and gateway ARP fire from the
  netif status callback once an address is actually assigned.
- DNS is enabled (`LWIP_DNS`); the DHCP client installs the leased resolver
  (option 6) automatically. An optional ifcfg `dns-nameservers <ip> [<ip2>]`
  line (up to two servers) overrides that: net-stack re-applies it from the
  netif status callback once an address is assigned, so it wins over DHCP; with
  static addressing it is the only resolver source. Omit it to keep DHCP's.
- Name resolution is exposed via `NET_IPC_RESOLVE`: the caller borrows the
  hostname read-only and net-stack drives `dns_gethostbyname()`, answering
  immediately for cached names and deferring the reply (from lwIP's DNS callback)
  otherwise, so a slow lookup never blocks the reactor. A static local host list
  maps `localhost` to `127.0.0.1` with no network round-trip. Clients use the
  shared helpers `wasmos_net_resolve()` (WASM/libc, `wasmos/net.h`) and
  `wasmos_sys_net_resolve_native()` (native libsys); the `/system/utils/host`
  tool (`host <name>`) resolves and prints an address.
- `net-stack` registers its PUBLIC endpoint as `net.stack`; client
  socket/ifaddr requests are dispatched there (registering the control endpoint
  had silently dropped them via the async event loop).
- `NET_IPC_IFADDR_ADD/DEL/LIST`, `NET_IPC_IF_SET_STATE`, and `NET_IPC_DHCP_SET`
  are implemented; the `/system/utils/ip` tool (`ip addr show|add|del`,
  `ip dev <name> up|down`, `ip dhcp <name> on|off`, `ip dns show|set|del`)
  inspects and edits interface addressing and the resolver at runtime.
  `ip dns set <ip> [<ip2>]` replaces the resolver list (via `NET_IPC_DNS_SET`,
  overriding DHCP), `ip dns del <ip>` removes one, and `ip dns show`
  (`NET_IPC_DNS_LIST`) reports the current servers. `ip dhcp <name> on` clears any static address and
  (re)starts the lwIP DHCP client; `off` stops it and leaves the current address
  in place. lwIP is IPv4-only with a single address per netif, so static
  addressing and DHCP are mutually exclusive on an interface (no address aliases).

### Interrupts

- Message-signalled interrupts are implemented end to end and are the default
  for both virtio devices. Vectors 48–63 (`MSI_VECTOR_BASE`, 16 slots) have ISR
  stubs and IDT gates, installed only where a LAPIC can receive the message
  write; `msi_alloc` refuses in pure-8259 mode.
- Authority is split three ways: the kernel owns the vector namespace and binds
  a vector only to an endpoint the caller owns; pci-bus owns configuration space
  and programs the device; the driver maps its own queues onto the entries. No
  "route on behalf of" path exists, so the endpoint-ownership check is intact.
- Interrupt events (`WASMOS_IPC_IRQ_EVENT_TYPE` 0xFF00,
  `WASMOS_IPC_MSI_EVENT_TYPE` 0xFF01) are generated from `abi/opcodes.yaml`
  and marked `sender: kernel`, like `WASMOS_IPC_HANGUP` and the watched-spawn
  `PROC_IPC_CHILD_*` events. `ipc_send_from` refuses a guest send of any of
  them (`wasmos_opcode_kernel_only`), so a guest cannot make a driver service
  its device or ack a line, and the generator refuses any other opcode with
  their values (#542).
- pci-bus keeps one record per function it programmed
  (`src/services/pci_bus/msi_bindings.c`) in a table that grows on demand; the
  only refusal is `MSI.NO_MEMORY`. The default aarch64 boot binds nine
  MSI-capable functions once a sound card is attached (#456).
- `pci-bus` is now a resident service (name `"pci"`, opcodes `0xd00`–`0xdff`)
  rather than a one-shot scanner, because it is the only holder of the
  0xCF8/0xCFC window. Its request loop blocks on `wasmos_ipc_recv_message`; moving
  it to the coroutine runtime is a follow-up needed once it must originate
  requests while serving (hot-plug).
- `mmio_write32` is the one primitive that lets a bus driver write a device
  register (`wasmos_phys_map` maps only firmware ACPI memory). It requires `mmio.map`
  and refuses any address overlapping usable RAM, so it cannot reach system
  memory.
- `virtio-net` uses three vectors (RX, TX, config) and its idle wait is a plain
  blocking wait; the timed RX drain survives only on the INTx fallback path.
  `virtio-rng` uses one. Both set `INTX_DISABLE`, so QEMU's shared IRQ 11 now
  has no user — the sharer/ack/deadline machinery in the kernel remains for ISA
  and any future INTx device, but nothing in the default boot exercises it.
- `ata` completion is interrupt-driven (IRQ 14 + `nIEN` cleared in Device
  Control, which nothing had ever written, so device interrupts had been masked
  at the drive all along). The sector waits no longer spin on the status
  register. Interrupt use is an optimisation, never a dependency: a
  routed-but-silent line is abandoned after a bounded number of empty sleeps and
  the driver reverts to polling.
- `ata` is a supervised unit (`ata@pci:00:01.1`, `restart=on-failure` on its
  initfs rule), respawned from the initfs. Killing it leaves `/boot`, `/user`
  and `/wfs` mounted and reading the same bytes (`tests/test_ata_restart.py`).
  It never assumes bus mastering: on every start it stops both bus-master
  engines and asks pci-bus to turn bus mastering on (`PCI_IPC_BUS_MASTER_REQ`),
  serving PIO until the answer, because the kernel cleared Bus Master Enable
  when the previous instance ended and a bus-master read programmed then moves
  no data.
- `ata` reads use bus-master IDE DMA when a PRD table can be backed (its own
  `wasmos_block_buffer_phys`), and PIO otherwise; the choice is reported once at
  startup rather than per request, because a per-request "dma fallback" line read
  like an intermittent failure when the fallback is neither intermittent nor a
  failure. The read direction is zero-copy: the driver resolves its borrow of the
  request's transfer buffer with `xfer_buffer_lent_borrow`, maps it with
  `dma_map_borrow` (`WASMOS_DMA_DIR_FROM_DEVICE`), lets the controller write
  those pages, then syncs and unmaps — on the failure path too, since the
  controller may have written part of the range before erroring out. A borrow
  that cannot be mapped degrades to PIO into the client's buffer, and the two
  outcomes log distinguishably ("direct DMA into client buffer" vs "staged copy
  into client buffer") because only one of them is actually copy-free. Writes
  are PIO out of the client's transfer buffer (`TODO(#981)` in
  `src/drivers/block/ata/ata.c`).
- Validated on `wasmos_defconfig` (WARP+SMP, 9/11 runs). The two failures were a
  `scheduler: no runnable thread` panic during early kernel self-tests, before
  pci-bus or either driver starts — see the scheduler race, not this path.

### Host Calls and Capabilities

- A package declares as many capabilities as it needs (#1240): the record
  count follows the header's `cap_count`, bounded only by the package's bytes.
  `wasmos_app_parse` keeps a view of the validated records
  (`wasmos_app_desc_t.cap_records`, walked with `wasmos_app_cap_next`) instead
  of a fixed `caps[8]` copy, `make_wasmos_app` grows its table with the
  manifest, and the libsys reader (`wasmos_wap_cap_mask`) dropped its 32-record
  bound. The on-disk format is unchanged (still v17). A parse failure is a
  packed `WASMOS_ERR_PACKAGE_*` code (`BAD_HEADER`, `BAD_CAPS`, `BAD_ASSETS`,
  `BAD_SECTION`). The vt declares `ipc.basic` again (nine records). The
  dependency table keeps its bound of 16, the watched-spawn reply's (#1247).
  Tests: `tests/unit/test_wasmos_app_caps.c` (twelve records parse, read back
  in order and are all granted at start; a count the package cannot hold is
  `BAD_CAPS`), the forty-record case of `test_wap_meta.c`, and
  `MakeWasmosAppCapabilityCountTest` in
  `tests/test_make_wasmos_app_capabilities.py`.
- A module whose entry export returns ends with what it returned (#556): WARP
  hands the entry's i32 result to the process manager as the exit
  status, where it used to be 0 whatever the entry returned. A driver whose
  `initialize()` failed therefore no longer reads as one that declined its
  device (exit 0 before READY), and is retried instead. The async service
  runtimes (wasm and native) return a rejected root task's own code instead of
  a bare -1; the AssemblyScript `coroutineMain` reports a coroutine it had to
  give up on as `WASMOS_ERR_DRIVER_EVENT_LOOP` instead of 0; chardev's
  bring-up failures are packed codes. Tests: `tests/test_entry_status.py`
  (`$?` of a fixture whose `initialize` returns `DRIVER.DEVICE_INIT`),
  `tests/unit/test_service_runtime_wasm.c`, and the stranded-coroutine case of
  `test_as_eventloop.ts`.
- Event-loop intents resolve only on a reply from the endpoint their request
  went to (#554): the C loop (`intent_destination`), the AssemblyScript
  `EventLoop` and the native loop match the sender as well as the request id;
  the Rust, Zig and Go mirrors of the C loop grew to match. Request ids are
  unique per sender only, and the vt's SUBSCRIBE to a newly bound serial driver
  carried the id of that driver's pending registration, which it took as a
  refused registration: under a late ACPI scan the serial driver gave up and
  was reported as declining its device. `tests/unit/test_libsys_event_loop.c`
  and `test_as_eventloop.ts` plant another peer's message with the same id
  ahead of the reply.
- A manifest capability the requester cannot give is refused in the spawn
  reply (#552): both spawn paths check every declared capability
  (`capability_manifest_name_check`, the decision the start's grant also
  makes) once the package is admitted and before any child exists, and answer
  `WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE`. A detached spawn used to be
  answered with a pid and the child then failed its start, so the workbench and
  explorer reported a started app that never ran.
  `tests/test_signed_packages.py` checks the requester's answer and that no
  child is created.
- Shared memory is GONE. The eight `shmem_*` host calls, their runtime
  implementations, the native-driver `shmem_*` hooks, the kernel `mm_shared_*`
  registry and `MEM_REGION_SHARED` are all removed; sharing is the
  transfer-buffer registry's job, where the CLIENT owns the buffer and lends an
  explicit READ/WRITE borrow. The window surface protocol moved with it:
  `GFX_IPC_GET_SURFACE_SPEC` / `ATTACH_SURFACE` / `DETACH_SURFACE` replace
  `ALLOC_SHARED_BUFFER` / `RELEASE_SHARED_BUFFER`, a present's damage list rides
  inside the attached surface at a byte offset, and the font calls carry a
  `font_raster_request_t` descriptor in a caller-owned buffer. No client
  performs a write-back before presenting: `xfer_buffer_map` places the
  buffer's own frames in linear memory
  (`tests/test_xfer_map_alias.py` pins it), which is what made the old
  per-present full-window self-copy removable.
- A window unmapped from linear memory is reused: each process keeps a window
  arena (the linear memory placements extended the formal size over,
  `linmem_window_arena.c`), and WARP places a new window in a free part
  of it before extending the formal size again. A resizing libui window no
  longer climbs its linear memory, leaving re-committed frames behind each
  surface it gave up, until physical memory runs out and other processes fail
  to grow (#418; `tests/test_xfer_map_churn.py`,
  `tests/test_window_resize_churn.py`, `tests/unit/test_linmem_window_arena.c`).
  The window test resizes a libui window 32 times through
  `GFX_IPC_RESIZE_WINDOW`, with no pointer, overlapping exchanges as a grip
  drag does.
- A left press on window chrome (close, maximize, title bar, resize handle)
  belongs to the compositor: the window sees the left button up until it is
  released, press and release included; other buttons still reach it. The
  resize handle overlaps the content's lower-right corner, and its press used
  to reach the window as a content press as well, which cleared the terminal's
  keyboard focus after every resize (#430; `tests/test_terminal_resize.py`,
  which also closes the terminal with its close button and checks the shell
  ends with the slot).
- A libui window can name a default keyboard target
  (`ui_component_set_default_focus`, Zig `setDefaultFocus`): a click on a
  component that takes no keys gives it focus instead of clearing focus. The
  terminal names its grid, so a click on its padding no longer leaves typing
  with nowhere to go (#431; `tests/unit/test_libui_window.c`,
  `tests/test_terminal_resize.py`).
- Host-call ids are no longer written in `abi/hostcalls.yaml`. The id IS the
  position (ring-3 syscall number and AOT rebind index), so the generator
  assigns it from list order; order is therefore the ABI, and removing a call is
  just deleting its entry.

- The three `dma_*` host calls decide nothing in the runtime shim.
  `hostcall_dma.c` holds the whole policy decision — argument signs,
  `POLICY_ACTION_DMA_BUFFER`, the granted direction, the per-mapping byte
  budget, and the window the resulting physical address must fall inside — and
  the shim (`warp/link_dma.cpp`) only marshals into it. It is a separate
  translation unit from the monolithic `link.cpp` for the same reason
  `link_ipc.*` is: the monolith does not compile for a host test.
  `test_hostcall_dma` runs its scenarios through the shim.
- A driver's register windows are kind-tagged (`wasmos_region_grant_t`): an
  I/O-port window or a memory-mapped one, both addressed as `(region, offset)`
  through the same `io_region_in*/out*` host calls, which resolve and perform
  the access once in `io_region.c`. A memory-mapped window
  is mapped uncached into the kernel MMIO slot at spawn (`device_window_map`);
  the driver holds no mapping. Device-manager resolves a `"bar"` region to the
  BAR's own kind, and a region it cannot supply refuses that device's spawn
  instead of shifting every later region down one index. No in-tree driver
  declares a memory BAR yet; the virtio drivers move to virtio-modern (memory
  BARs) next.
- Device-manager spawns every PCI and ACPI rule driver by path with
  `PROC_IPC_SPAWN_WATCHED`, which carries its startup args and all of its
  windows together; a driver with declared windows no longer has to be spawned
  by boot-module index without args. The spawn is not waited on: the child's
  `CHILD_READY` retires the rule. A driver that stays alive without becoming
  ready within 5 s is given up rather than spawned again (the synchronous form
  answered a timeout with an error while the child kept running, and the retry
  started a second driver for the same device).
- `virtio-rng` runs on the virtio 1.x PCI transport (`wasmos/virtio_modern.h`):
  its registers are a memory-mapped BAR 4 window and it uses no I/O port. A
  driver may read the config space of the function its spawn profile names,
  which is how it finds those registers. device-manager describes a driver on
  `/boot` by path (`PROC_IPC_MODULE_META_FILE`), so declared windows work for
  drivers outside the boot image, and a DMA grant carries the budget the
  driver's manifest declares instead of a fixed page.
- virtio-net and virtio-blk use the same transport. virtio-blk (Zig) reaches
  the C transport through `virtio_modern_shim.c`, as it reaches the virtqueue
  core through `vring_shim.c`, so the two languages share one implementation.
  Under VERSION_1 the virtio-net header is 12 bytes.
- The kernel-log port is a virtio console by default: virtio-serial follows
  the kmsg ring (the logger's `logger_stage.c`, tagged `[virtio-serial]`),
  replays it from boot and writes it to port 0, which QEMU connects to a file
  (`syslog.log` for the run targets, a per-session file in the harness). The
  shipped `kernel.cmdline` is empty; `log.serial=com2` remains the x86_64
  alternative, written by the kernel itself, and is what the kernel self-test
  runners and the tests reading shutdown or panic output select
  (`QemuConfig.klog_port = "com2"`). The virtio port carries nothing after its
  driver is gone.
- virtio-serial negotiates MULTIPORT and serves the console's named ports
  (#244): control queue handshake (DEVICE_READY, PORT_READY, PORT_NAME,
  PORT_OPEN both ways), per-port receive buffers posted at a client's first
  OPEN and held back while unread (host backpressure, no drops), one MSI-X
  vector or a routed and acknowledged INTx line, all on one event loop with no
  synchronous exchange. Clients await the service `virtio-serial` and send
  OPEN / READ / WRITE / CLOSE (`0x830`-`0x833`) with a `virtio_serial_request_t`
  in a client-owned transfer buffer; READ and WRITE replies are deferred, and a
  deferred answer a full client queue refuses is retried, never dropped;
  failures are the packed `vserial` domain (56). Transmit buffers are per port
  (transmitq0 keeps the kernel log's pool), so a stalled host holds back only
  its own port. CONSOLE_PORT is answered PORT_OPEN(1). The kernel log still goes
  to port 0 from DRIVER_OK on, ahead of the handshake, with or without
  MULTIPORT. `tests/test_virtio_serial_ports.py` (battery `cli-and-logs`)
  drives `examples/c/vserial_echo` over Unix-socket virtserialports
  (`QemuConfig.vserial_ports`): echo, CLOSE, hangup, unplug/replug, a full
  client queue, two stalled hosts, and the `max_ports=1` path. Open: a second
  console's named ports (#1274), RESIZE and console input (#1275).
- Guest-visible capability behaviour must not depend on the engine. Where a
  difference is unavoidable, the scenario table carries an explicit `divergent`
  flag that asserts the two still differ, so converging them forces the row to
  be reclassified rather than left describing a fixed problem. No DMA row is
  currently divergent.
- Every frame the kernel hands a process arrives zero-filled (#1318).
  `dma_region_reserve` clears a granted run once for WARP's `region_alloc` and
  both native `dma_region_alloc` paths. A refused run is never written
  (`test_hostcall_dma`). A process's block buffer comes from
  `block_buffer_alloc` (`test_block_buffer`). Ring-0 native `vm_map` pages come
  from `nd_alloc_zeroed`, matching ring-3's zero-on-first-touch. That ring-0
  path has no host test.

### Process Lifecycle

- A spawn answered at the child's READY (`pm_poll_sync_spawn`) is answered
  READY when the child latched it, even if it has ended since; otherwise it
  fails with `proc_spawn.DIED_BEFORE_READY` when the child ended first and with
  `proc_spawn.READY_TIMEOUT` at its deadline (the child runs on), each with the
  child's pid in `arg2` (#985, doc 09 "Spawn Variants"). The READY answer of
  `pm_handle_notify_ready` carries the same `app_flags` as the poll's. sysinit's
  `start` names both codes in its failure line and resends while the PM is
  busy, as `spawn` does; the kernel broker self-test names them and retries
  neither. libsys's synchronous `wasmos_sys_spawn_sync` /
  `wasmos_sys_spawn_path_sync` are retired. Pinned by
  `tests/test_spawn_ready_codes.py` (sysinit `start` of `examples/entry_status`
  and `examples/ready_never`; `examples/spawn_reply_probe`'s view of the reply
  words, with `examples/ready_then_exit`).
- A process may end with `PROC_EXIT_REASON_DEVICE_GONE` (#716, doc 43): by
  itself through the `proc_exit_reason` host call or the native `EXIT_REASON`
  syscall (18), which accept only `EXITED` and `DEVICE_GONE` and return
  `proc_pm.BAD_EXIT_REASON` otherwise, or killed for it by its parent through
  `PROC_IPC_KILL` `arg2`. The supervisor and `svc` name it "device gone" but
  still judge it a failure (#718). The record subscribe/list requests answer
  `devmgr.UNSUPPORTED_QUERY` (#719), and the supervisor refuses `SUPERVISOR_UNIT_FLAG_DEVICE_GONE` with `BAD_DESC`
  (#718). acpi-bus publishes each device's namespace path (ACPI descriptor
  v2). Pinned by `test_process_lifecycle` (kill reason, self-exit reasons),
  `test_acpi_enum` (the path) and `tests/test_supervisor.py` (a unit ending
  device gone; a refused self-recorded trap).
- device-manager holds every PCI, ACPI, block and volume record in one
  growable table keyed by `(identity, generation)` (#717, doc 43 "Device
  Records"; no `DEVICE_REGISTRY_CAP`/`BLOCK_`/`VOLUME_REGISTRY_CAP`). An ACPI
  record's identity is `acpi:` and its namespace path; a republication keeps
  the generation, a retirement ends it. Rule bookkeeping (spawned, given up)
  is per record, and sysfs `devices/` tokens carry the generation, so a token
  of a retired record renders "node gone". A publication of another live
  publisher's identity is refused `devmgr.IDENTITY_TAKEN`.
  `DEVMGR_UNPUBLISH_DEVICE_DESC` removes a record for its publisher: the
  drivers started for it are stopped (a spawned child killed `DEVICE_GONE`, a
  supervised unit retracted), a spawn in flight for it is cancelled, and its
  rules match the next generation afresh. A publisher that ends orphans its
  records for `WASMOS_BLOCK_HOLD_MS`; a successor republishing one within the
  hold adopts it unchanged, and the rest are removed deepest first. Every PCI
  and ACPI driver is spawned watched, so its pid is known for the stop. No
  publisher sends a removal yet; no event announces one (#719), and a
  removed volume's mounts stay attached (#721). Pinned by
  `test_device_manager_records` and `test_device_manager_block_rules`.
- A refused spawn says which step refused it (#617, #333). The kernel's
  process creation returns a `process`-domain code per step (`TABLE_FULL`,
  `THREAD_TABLE_FULL`, `ADDRESS_SPACE`, `NAME_TOO_LONG`, `MAIN_THREAD`,
  `KERNEL_STACK`); the process manager's own steps are `proc_spawn` codes
  (`APP_SLOT_ALLOC`, `PACKAGE_STORAGE`, `BAD_PACKAGE`, `NO_RUNTIME`,
  `RUNTIME_SETUP`, `WATCH_ATTACH`) and `SPAWN_FAILED` means the kernel's
  creation failed. `PROC_IPC_SPAWN_WATCHED` (descriptor v5) is the first reply
  carrying a cause chain: the process manager writes `{flags, chain}` into the
  spawner's descriptor, `SPAWN_FAILED` over its `process` cause. The terminal,
  workbench, supervisor and device-manager log the chain; one-word replies
  (`PROC_IPC_SPAWN_PATH`, module spawns) carry the head, and `spawn_path` logs a
  `process` cause. Pinned by `test_process_lifecycle` (step codes),
  `test_pm_errors` (the wrap rule) and `tests/test_spawn_refusal.py` (the
  chain as the spawner reads it).
- `ps` reports what a process costs and what its threads do (#508). The state
  is derived from the threads, so a service parked in its receive loop reads
  `blk` rather than `run`. Memory is committed, per pid:
  `linmem` (WARP slot pages -- committed on first access, not
  on `memory.grow`), `kstack`, `kmem` (WARP allocator blocks and paged memory
  -- executable code included -- charged to the pid bound at allocation, the
  package image PM copied, a native image) and their sum
  `mem`; `ps --human` prints binary units. Page tables are not counted (#511). Pinned by `test_process_lifecycle` (state, plumbing) and
  `tests/test_cli.py` (`linmem_hold` reads `blk` with its committed MiB).
  The `ring` column (and `ring=` in `ps tree`) is `process_stats_t.ring`, the
  value `/sys/proc/<pid>/ring` serves, carried in the padding slot at offset
  76 of the 80-byte `wasmos_proc_stats_t`. Pinned by
  `tests/test_ps_lists_every_process.py` (net-stack 0, font-service 3, a WASM
  guest 3, agreeing with sysfs).
- A package is read for a spawn by a deferred path job, not a blocking read:
  `PROC_IPC_SPAWN_PATH`, `_PATH_SYNC`, a path-named `_WATCHED` and
  `PROC_IPC_MODULE_META_FILE` start an fs-manager STAT/OPEN/READ chain and
  answer from the PM run loop once the whole file is in PM-owned pages
  (docs/architecture/09, "Deferred Path Reads"). Each step is an owed kernel
  message (`ipc_kernel_send_owed`), never refused by a full fs-manager queue,
  sent through a per-reply-endpoint send gate (`pm_fs_send_gate.c`) that keeps
  at most 32 requests outstanding and frees a place only for a matching answer
  (#1138). A package is no longer bounded
  by the 2 MiB transfer buffer: `tests/test_spawn_large_module.py` spawns a
  4.6 MB signed package (`examples/c/big_probe`). The broker's spawn plan for a
  `#!` script is still a blocking request (TODO in `pm_path_job_start_broker`).
- A process carries two tags: `runtime_tag`, its subsystem (what `ps` and
  `/sys/proc/<pid>/runtime` report), and `host_tag`, the subsystem of the
  package that runs it (`/sys/proc/<pid>/host`, and the dispatcher's WARP
  linear-memory resync key). A brokered spawn takes the broker's registered
  runtime tag from the path job (`broker_runtime_tag`), so a `#!wamos-script`
  script reports `WSCRIPT` / `WARP`; every other process reports one tag in
  both (#1265). Pinned by `test_process_lifecycle`, `test_pm_sysfs_format`,
  the broker self-test's `[test] broker child` line
  (`tests/test_volume_manager.py`) and `tests/test_sysfs.py` test_9d.
- Every process ends with a `PROC_EXIT_REASON_*` beside its exit status
  (`EXITED`, `TRAPPED`, `FAULTED`, `KILLED`, `START_FAILED`), recorded at the
  exit site and returned in the `PROC_IPC_WAIT` reply's `arg2` and, for a zombie,
  `PROC_IPC_STATUS`'s `arg3`. `PROC_IPC_STATUS` also distinguishes
  `PROC_STATUS_READY` from `RUNNING`. A kill replaces an exit the process staged
  but had not completed. A native module's entry runs inside its start hook, so
  a native driver that returns non-zero is reported `START_FAILED` (TODO in
  `pm_app_entry`). The supervisor reads it from `PROC_IPC_CHILD_EXITED`.
- An endpoint's hangup destinations have no fixed count: one record per live
  endpoint it has sent to, and each release drops the records naming the
  endpoints it released (`ipc_endpoints_drop_dead_contacts_locked`). A boot's
  process-manager endpoint holds about 75. Host-tested in `test_ipc` (H9, H10).
- `lsof [pid]` (`src/utils/lsof`) lists open files with the absolute path each
  was opened as: fs-manager records it per fd and lists it through
  `FSMGR_IPC_LIST_OPEN_REQ` (client-owned buffer, cursor-paged). Another
  process's files need the `fs.inspect` capability (vt, shell and `lsof` hold
  it). Host-tested in `test_fs_manager_clients`; `tests/test_lsof.py` runs it in
  QEMU against a `fs_leave_open ... hold` fixture.
- `lsipc [pid]` (`src/utils/lsipc`) lists IPC endpoints with their owner, queue,
  waiters, select watch, refused sends and live peers, through the
  `ipc_endpoint_next` / `ipc_endpoint_contacts` host calls
  (`src/kernel/hostcall_ipc_info.c`). Host-tested in `test_ipc` (L1-L3);
  `tests/test_lsipc.py` runs it in QEMU.
- `PROC_IPC_SPAWN_WATCHED` spawns from a path with the spawner watching:
  `PROC_IPC_CHILD_READY` / `PROC_IPC_CHILD_EXITED` (pid, status, reason) go to a
  notify endpoint the spawner owns, reserved before the child exists and
  delivered with the hangup guarantee (`ipc_owed_t`, the generalised hangup
  record). The child's `[deps]` come back in the request descriptor, and the
  child is auto-reaped. Host-tested in `test_ipc` (O1-O6) and
  `test_process_lifecycle`; the PM handler is exercised end to end by the
  supervisor (`tests/test_supervisor.py`).
- The process manager answers every request it serves, on `proc` and on its
  sysfs owner endpoint, with a reserved reply (`ipc_reply_reserve` /
  `ipc_reply_post`, doc 09 "Reserved Replies"): a client whose endpoint is full
  when the answer is ready still receives it. A source owed
  `IPC_REPLIES_OWED_MAX` (32) replies is refused at its send with
  `IPC_ERR_FULL`; a request whose reply cannot be reserved is refused with
  `WASMOS_ERR_PROC_PM_REPLY_RESERVE` and not performed. Host-tested in
  `test_ipc` (RR1-RR6); `tests/test_pm_reply.py` runs it in QEMU. Guest
  services (fs-manager) still retry a reply on a full queue a bounded number of
  times (#1087).
- The `supervisor` service (a boot module, spawned by kernel init right after
  the process manager) keeps submitted units running, and owns the boot chain:
  it records fs-manager, fs-tmpfs, fs-init and device-manager as `critical`
  units (`k_boot_units`) and spawns them in that order from their boot modules
  (`module:<app name>`, a watched spawn with `SPAWN_WATCH_FLAG_MODULE`,
  descriptor v3), so their deaths are named and end the system (`svc kill
  device-manager` halts it, `tests/test_supervisor.py`). Kernel init spawns
  only the PM and the supervisor, then waits for /wasmos and spawns sysinit; the
  boot milestone counts 8 required units (the keyring among them). device-manager sends READY once
  `devmgr.inv` and `devmgr.query` are registered, not after enumeration. A unit arrives as a one-line
  spec in `SUPERVISOR_IPC_SUBMIT_REQ` (`<unit> <path> [restart=never|on-failure|
  always] [class=optional|required|critical] [tty=<slot>] [probe=<s>]
  [-- args]`, defaults on-failure / optional / 10 s) and is spawned with
  `PROC_IPC_SPAWN_WATCHED`. A unit with no READY within 10 s is killed and
  counts as failed; a restart waits a backoff of 250 ms doubling to 30 s, reset
  once the unit has been READY for 10 s (and, when probed, has answered a
  probe); the fifth end within a sliding 60 s window gives the unit up (one
  `[supervisor] <unit> failed ...` line). Under `restart=always` a clean exit
  restarts too and counts toward the window. A critical unit is never restarted:
  its first end logs `[supervisor] critical unit <unit> died (...)`, dumps the
  unit table to the kernel log, and runs the orderly shutdown sequence, then
  powers off, or reboots under kenv `supervisor.on_critical=reboot` (no
  reboot-loop guard yet). `SUPERVISOR_IPC_LIST_REQ` reports the table, one
  `wasmos_supervisor_unit_record_t` per unit, into a buffer the caller owns and
  lends READ|WRITE (layout version 3, with the liveness fields and the parent),
  in submission order; `svc list` asks for 32 and asks again with room for the
  total when that was short, and says the listing is incomplete if it still is
  after three tries (`svc status` then does not claim the unit is missing).
  The unit table is an idtable (`src/shared`, doc 35) in the supervisor's heap
  with no fixed size (it was 32 slots; a boot holds about 23 units); a unit is
  found by its id across a spawn reply, a retracted unit is released at once,
  and a unit whose spawn request cannot be sent is retried after the minimum
  backoff while the units after it spawn. All times scale by kenv
  `supervisor.timescale` (1-100, default 1). The policy is `supervisor_unit.c`,
  host-tested in `test_supervisor_unit`.
- Parent links and retraction: a spec's `parent=<unit>` binds a unit to a unit
  already held. A parent's restart kills and respawns the child at once
  (`[supervisor] <child> stopping: its parent <p> restarts`, then `... ended
  for its parent ...; restart N now`); a parent that stops or gives up holds
  the child `degraded`. Neither counts against the child; a critical child so
  stopped halts the system. `SUPERVISOR_IPC_RETRACT_REQ` (`svc retract`)
  withdraws a unit and its subtree without a restart or a failure, refused for
  a tree holding a critical unit. `SUPERVISOR_IPC_STOP_REQ` (`svc stop`) ends a
  unit without a restart or a counted end (`[supervisor] <unit> stop
  requested; killing pid N`, then `... stopped (...)`) and degrades its
  children; `SUPERVISOR_IPC_START_REQ` (`svc start`) brings a stopped, failed
  or degraded unit back with its intensity window cleared, and its degraded
  children with it (`[supervisor] <unit> starting`). No in-tree unit sets `parent=` yet: the
  storage and network clients are to rebind to a restarted driver instead
  (`tests/test_supervisor.py` covers the mechanism with `sv_probe stay`).
- virtio-blk is supervised (`virtio_blk@pci:<function>`, `restart=on-failure`).
  fs-wfs follows its disk's `block` instance across a driver restart: a hangup
  or class REMOVE unbinds it, the class ADD of the new instance rebinds it and
  moves its request-buffer grant, and the mount, open files and the fs-wfs
  process carry over (host: `test_wfs_read.c`; QEMU: `tests/test_ata_restart.py`
  on x86_64's whole-disk `/wfs`). Under `/vwfs`, a partition, the partition
  manager is the layer that follows the driver and holds its transfers
  (`tests/test_wfs_virtio_blk.py`, `svc kill` of the driver). virtio-blk registers its
  class only after resolving device-manager and sends READY without waiting
  for the acknowledgement (`notifyReadyNowait` in the Zig driver shim), since a
  wait on the PM after the registration closed a cycle through
  partition-manager's synchronous probe.
- partition-manager follows a restarted disk driver too: a hangup or REMOVE
  for the disk's endpoint unbinds the disk, and the ADD of the new instance
  rebinds it without re-reading its table, so its partitions and the mounts on
  them carry over (`tests/test_partition_manager_disk_arrival.py`, three `svc kill`s under
  a FAT mount on a virtio-blk partition). partition-manager and volume-manager
  forget an ended backend's buffer grants (`backends.zig`), so each restart's
  new endpoint is lent them.
- fs-fat on a whole disk follows its driver the same way (`fat_block.h`):
  subscribed to `block` before the class enumeration, rebinding on the
  successor's ADD (`tests/test_fat_virtio_blk.py`, three `svc kill`s under a
  whole-disk FAT mount; `tests/unit/test_fat_block.c` for the in-flight cases).
- fs-fat's bring-up holds no synchronous request/reply (#673): IDENTIFY and
  the mount are the reactor's first op, the `block` and `volume` class
  enumerations and the `fs.backend` registration are sent and answered in the
  loop, and a disk driver that has not registered yet is waited for through
  its class ADD instead of a lookup loop. A server that ends during IDENTIFY
  or the mount's read is followed like any restart
  (`tests/unit/test_fat_bringup.c` drives `initialize` against a scripted
  kernel; `test_fat_block.c` covers `fat_block_identify`).
- A disk driver's restart is invisible above its block clients. fs-fat,
  fs-wfs and partition-manager HOLD a transfer the ended driver never
  answered, and one asked for while no driver serves the disk, and resend it
  to the successor under a new request id (a zero-copy destination
  reborrowed to it). The hold lasts `WASMOS_BLOCK_HOLD_MS` (30 s,
  `abi/constants.yaml` `block_hold`) from the driver's end; a driver not back
  by then is taken to be gone, and transfers fail with
  `WASMOS_ERR_BLOCK_DEV_GONE` until one returns. The three restart tests read
  right after each `svc kill`, then `svc stop` the driver, start a detached
  `cat` of a file not read before, require the hold line
  (`[fat]`/`[fs-wfs]`/`[partition-manager] ... hold...`) and no content, and
  `svc start` the driver, after which the content must arrive; host cases in
  `test_fat_block.c`, `test_wfs_read.c` (the WFS stub now has a clock) and
  `test_partition_inflight.zig`.
- Liveness: a unit whose `PROC_IPC_NOTIFY_READY` carries
  `PROC_READY_FLAG_LIVENESS` names its event-loop endpoint in arg0; the PM
  records it only when the sender owns it and passes it on in
  `PROC_IPC_CHILD_READY`'s arg1. The supervisor sends that endpoint
  `WASMOS_IPC_HEALTH_REQ` every probe period, one probe outstanding at a time;
  three in a row unanswered when the next is due and it logs `[supervisor]
  <unit> missed 3 liveness probes; killing pid N` and kills the unit, which
  then counts as a failure under its restart policy. The answer
  (`WASMOS_IPC_HEALTH_RESP`) comes from the event loop itself --
  `wasmos_sys_event_loop_poll`, `wasmos_sys_native_event_loop_poll` and the
  AssemblyScript `EventLoop` answer before intents and handlers -- so a loop
  parked in a nested receive or stuck in a handler does not answer, and a busy
  one that keeps returning to its loop does. No boot service opts in yet; only
  `sv_probe`'s `hang-once` and `busy` modes do.
- `PROC_IPC_KILL` is judged by its sender: the PM kills through
  `process_kill_for(sender, ...)`, so a parent can kill its child. Before, the
  parent check ran against the PM's own pid and refused every kill not of a PM
  child, so the supervisor's kills (missed READY, missed probes) did nothing.
  Failures answer `WASMOS_ERR_PROC_PM_KILL_NOT_CHILD` / `_BAD_ENDPOINT` /
  `_NO_CALLER`.
- The supervisor is a critical process: kernel init marks it with
  `process_set_critical` once spawned, and any exit of a critical process logs
  `[kernel] critical process <name> (pid N) ended (...)` and panics with
  `critical_process_ended`. A supervisor that cannot set itself up exits, and so
  panics. kenv `supervisor.fault=trap` (via `kernel.cmdline`) makes it trap on
  its first submission, which is how `tests/test_supervisor.py` checks that.
- `sysinit.rc` hands vt, logger, fontsvc, gfxcomp and the console shell
  (`cli@tty1`, `restart=always`, pinned to slot 1) to the supervisor with the
  script engine's `service` line; sysinit finds the supervisor by name watch and
  continues once a unit is accepted, not once it is up. Apps (chardevc, the gfx
  apps) are still plain `spawn`s, and device-manager spawns the drivers whose
  rule names no restart policy itself. `svc submit <spec>` submits from the
  shell, `svc list` prints the unit table and `svc status <unit>` one unit,
  including its liveness record; `svc kill <unit>` kills a unit's running
  instance (`SUPERVISOR_IPC_KILL_REQ`, a `wasmos_supervisor_unit_desc_t`
  naming it), logged as `[supervisor] <unit> kill requested; killing pid N`,
  and the end counts as a failure under the unit's policy. It is refused with
  `WASMOS_ERR_SUPERVISOR_NO_UNIT` or `_NOT_RUNNING`. `sv_probe` is the test
  unit that crashes, hangs or stays busy on demand. Not yet: liveness for the
  boot services, and operator commands that stop, start or restart a unit
  without the end counting as a failure.
- An ACPI rule with `ENV{RESTART}="never|on-failure|always"` makes
  device-manager submit the driver to the supervisor instead of spawning it:
  the unit is `<template>@acpi:<io base>` (`rtc@acpi:0070`), carries the rule's
  args and the I/O/IRQ caps a direct spawn would, and is logged as
  `[device-manager] handed to the supervisor: <spec>`. The supervisor is found
  by name watch and the submit is an intent on a loop device-manager pumps from
  IDLE; the reply retires the rule. A submission that cannot be sent (no
  supervisor bound yet) spawns the driver directly. `default.rules` sets
  `on-failure` for rtc, keyboard, mouse and virtio-rng; virtio-blk, ata and
  virtio-net stay device-manager-spawned until their clients' rebind is
  decided. Clients rebind on
  their own (vt and gfxcomp through name watches on hangup; `date` per run).
  `tests/test_supervisor.py` kills `rtc@acpi:0070` with `svc kill`, sees a new
  instance come up with its I/O grant, and reads the clock through it.
- The vt is restartable: `svc kill vt` brings back the vt and, behind it, the
  console shell. The kernel drops the console-ring registration when its owner
  is reaped (`klog_release_ring`); it used to keep writing console text into
  the dead vt's freed transfer-buffer frames. A shell exits with
  `WASMOS_PEER_GONE` on its vt's hangup and is restarted, and it dispatches
  pushes from its idle wait, so a queued hangup no longer leaves it spinning
  on its read step. A name bind a subscriber's full queue refused is retried
  on each PM dispatch (`service_name_watch_retry_pending`), and an
  `ENV{RESTART}` value that does not extract rejects its rule. Shutdown
  ordering asks the class registry about each process
  (`service_class_registry_provided_by`) instead of copying the first eight
  providers.
- Clients follow a restarted provider (`architecture/15`, the client table
  under "Clients rebind"). `wasmos_ipc_call` and `wasmos_sys_ipc_call_native`
  return `WASMOS_PEER_GONE` when the server hangs up before answering, instead
  of waiting forever. libui (C, Zig, AssemblyScript) closes the window on the
  compositor's hangup or the font service's end (`peer_gone`), and the app
  exits with `WASMOS_PEER_GONE`. workbench is a supervised unit
  (`restart=always`) that comes back after a gfxcomp or fontsvc restart, and
  follows rtc by name watch. The logger keeps its kernel-log position in kenv
  `logger.seq`, so a restarted logger does not append the ring again.
  `tests/test_supervisor.py` (SupervisorClientTests) restarts logger, gfxcomp
  and fontsvc under their clients.
  A process slot no longer passes its last occupant's ready gate
  (`require_explicit_ready`) to the next process spawned into it: an app that
  reused a service's slot never latched its implicit READY, and the supervisor
  killed it at its READY deadline on every restart.
- A PCI DMA driver's device is quiesced by the kernel when the driver ends
  (`src/kernel/pci_config.c`, `architecture/10` "Device Quiesce"): a spawn
  profile with `DEVMGR_CAP_PCI_FUNCTION` names the function
  (`wasmos_spawn_dma_caps_t.pci_function`), and the reap -- first, before the
  spawner's `PROC_IPC_CHILD_EXITED` and before any DMA region or borrow is
  released -- clears Bus Master Enable and MSI/MSI-X enable and sets INTx
  Disable, logging `[pci] quiesced <bb>:<dd>.<f> ...`. Config space is the
  kernel's: pci-bus uses `pci_config_read` / `pci_config_write` (capability
  `pci.config`), serialised with the quiesce, and no longer holds the
  0xCF8-0xCFF port window. pci-bus hands an MSI binding whose owner died to the
  function's next driver. device-manager puts the function into a PCI
  driver's descriptor grants and accepts `ENV{RESTART}` on PCI rules
  (`<template>@pci:<bb>:<dd>.<f>`); the supervisor takes a DMA unit that names
  its function. virtio-rng is supervised: `svc kill virtio_rng@pci:00:04.0`
  quiesces it, the new instance rebinds MSI-X and serves entropy
  (`sv_probe entropy`, `tests/test_supervisor.py`). A successor on the INTx
  fallback (virtio-blk, virtio-rng) asks pci-bus to arm its function
  (`PCI_IPC_INTX_ENABLE_REQ`: bus mastering on, INTx Disable cleared) without
  waiting and holds its work until the answer; `VirtioBlkIntxFallbackTest`
  restarts both on `vectors=0` devices. virtio-net has no such request yet.
  Host-tested in
  `test_pci_config`, `test_device_manager_unit`, `test_supervisor_unit`.
- Hardware grants and unit control are capability-gated
  (`architecture/10`, "Requester Checks"). Every spawn whose profile sets a
  `cap_flags` bit -- the five `PROC_IPC_SPAWN_*CAPS*` forms and a watched spawn
  with a capability descriptor -- requires the requester to hold `spawn.grant`
  (device-manager, supervisor) and is otherwise refused with
  `GRANT_NOT_AUTHORIZED` before a child exists (`pm_caps_grant_allowed`).
  The supervisor requires `svc.control` (sysinit, device-manager, `svc`) to
  submit, kill, retract, stop or start a unit or declare the boot set, and `spawn.grant` too for a submission
  carrying a capability descriptor (`sv_authorize`); listing is open. It asks
  the kernel what a sender holds with the `ipc_endpoint_has_cap` host call on
  the request's source endpoint; capability kinds are ABI as `WASMOS_CAP_*`
  (`abi/constants.yaml`). Host-tested in `test_pm_caps`,
  `test_supervisor_unit` and `test_hostcall_ipc`.
- Packages are signed and a manifest's privilege is checked
  (`architecture/10`, "Signed Packages"). The build signs every `.wap` with
  Ed25519 (`libs/monocypher` 4.0.3; the `.wap` ends in a signature record
  naming the key) using `WASMOS_SIGNING_KEY` or a development seed it creates
  once in the build directory, compiles that system key into the kernel, and
  installs it and a second, app key as PEM in `/boot/system/keys/`. A signed
  package no trusted key verifies is refused at spawn
  (`WASMOS_ERR_PROC_SPAWN_UNTRUSTED`); an unsigned one starts with `ipc.basic`.
  A package importing a host call its runtime does not provide is refused at the
  same admission step (`WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL`), with the import
  named in the kernel log and the reason printed by the CLI.
  The keyring service registers the PEM keys in `/boot/system/keys/` --
  Ed25519, or RSA of 2048 to 4096 bits, whose RSASSA-PSS (SHA-512) signatures
  the kernel verifies with an mbedTLS subset -- with the kernel at boot
  (`test_keyring.py`, `test_wasmos_app_rsa`). `trust allow <app.wap>` lets a
  package no trusted key verifies start anyway -- its SHA-512 digest goes on
  the kernel's allowlist and into `/boot/system/keys/allow.lst`, and it runs
  from bytecode with `ipc.basic` -- and `trust add-key <key.pem>` trusts a
  publisher's key at run time; `trust list` shows both, and `trust disallow` /
  `trust remove-key` withdraw them by leading hex digits (the system key
  excepted). Changes need `keyring.admin`, held by the console shell
  (`test_trust.py`). The keyring also holds the TLS CA roots of
  `/boot/system/net/certificates/ca-certs.pem`, each CERTIFICATE block as DER
  (header, offset/length table, DER), and copies them into a transfer buffer
  the process sending `KEYRING_IPC_CA_ROOTS_REQ` owns and lends it WRITE,
  answering the size when the buffer is too small; nothing is shared between
  processes, so a keyring restart leaves its clients' trust intact. The
  bundle is read once over the keyring's fs channel, with no retry; a failed
  read, or an absent or certificate-less bundle, holds none (`keyring.NO_CA_ROOTS`)
  (`test_keyring_ca_roots.py`, `test_keyring_pem`, `test_libtls_ca_store`;
  #1061). A package signed by a
  key the keyring registered is a publisher's and gets `dma.buffer` at most. The build signs the `examples/`
  apps that need nothing else with its app key. A manifest
  capability beyond `ipc.basic` is granted only to a package that verifies;
  a kind that acts on requests also needs the requester to hold it or
  `spawn.grant` (`capability_manifest_grant_check`), so the shell holds
  `svc.control` for `svc`. Refusals are logged `[pm] refused <cap> to
  <package>: <reason>`. Device-manager accepts inventory records only from
  `inventory.device` (pci-bus, acpi-bus) and `inventory.storage` (block
  drivers, partition and volume managers) holders. Tested in
  `test_signed_packages.py`, `test_devmgr_inventory_auth.py`,
  `test_capability`, `test_wasmos_app_deps`. The SDK ships Monocypher as
  `libmonocypher.a` for apps (`test_sdk_monocypher.py`).
- Boot milestone: when sysinit.rc has run to its end, sysinit sends
  `SUPERVISOR_IPC_BOOT_SUBMITTED_REQ` (finding the supervisor by name if no
  `service` line did), and the units the supervisor then holds are the boot
  set. Once every required or critical one is up -- READY and, if probed, a
  probe answered; not `stable_ms`, which would add 10 s -- it logs
  `[supervisor] boot complete at <ms> ms: <n> required units up` once; a
  required boot unit that fails or stops first gives `[supervisor] boot
  failed: required unit <unit> ...` instead. The harness's `require_prompt`
  waits for the line after the prompt (`await_boot_complete`, host-tested in
  `tests/test_boot_diagnosis.py`) and raises naming the unit on a failed boot;
  `boot_complete=False` skips it.
- Kernel init spawns sysinit once fs-manager says /wasmos is mounted, not once
  device-manager is READY (which says its endpoints are live, not that any
  volume is mounted). It subscribes to the name `fs.vfs`, looks it up, then
  sends `FSMGR_IPC_MOUNT_WAIT_REQ` for `/wasmos` in a buffer it owns and lends
  READ to fs-manager; fs-manager answers when a backend serving exactly that
  path registers, or at once if one has (`wasmos_fsmgr_mount_wait_desc_t`, a
  4-slot waiter table, waiters dropped on hangup). One sysinit spawn then
  reads its module; `[init] /wasmos is mounted; spawning sysinit` is logged
  once. If fs-manager has not answered within 60 s of device-manager's spawn,
  the boot panics with `init_no_system_mount`, naming the `system.volume=`
  uuid it looked for. Starting sysinit this early
  overlaps its spawns with the mounts device-manager still makes, which
  exposed a PM <-> fs-manager wait cycle: fs-manager answered a mount
  request's spawn reply by pulling the backend class from the PM
  synchronously, while the PM waited on fs-manager for a module read. The
  mount reply now waits for the backend's class event instead. A second cycle
  of the same kind ran through a backend: fs-manager creates mount points in a
  backend synchronously as soon as it registers (`/nested` in `/wfs`), while
  fs-wfs sat in the synchronous `wasmos_sys_notify_ready`, waiting for the PM.
  fs-fat and fs-wfs now send READY with `wasmos_sys_notify_ready_nowait` and
  do not wait for the ack.
- `process_set_ready` and `process_set_running` refuse a transition whose owner
  is already `exiting` or ZOMBIE; they do not panic on it. Both return a status
  (1 = transitioned, 0 = raced), every caller gates its `sched_enqueue_thread`
  on that status, and each refusal is counted
  (`SCHED_DEBUG_SET_READY_EXITING`, `SCHED_DEBUG_SET_RUNNING_EXITING`) with a
  power-of-two rate-limited report. Refusing is the contract, not a fallback:
  no caller holds anything that excludes a concurrent kill or exit, so a
  sibling-requeue racing its owner's teardown is reachable from every call site.
- Two of those four enqueue sites — the `PROCESS_RUN_EXITED` and
  `PROCESS_RUN_THREAD_EXITED` sibling-requeues in `process_schedule_once_impl` —
  used to enqueue unconditionally. The panic was hiding that: the process died
  before reaching the enqueue, so "enqueue a thread under a dying process" was
  unreachable in practice and unguarded in code.
- `process.c` is host-testable behind `WASMOS_PROCESS_TEST_SEAMS`, which replaces
  its six inline-asm sites, the `KERNEL_HIGHER_HALF_BASE` alias helper and the
  saved-context rip/rsp validator — the arch facts a lifecycle question does not
  depend on — and exposes the two lifecycle transitions as `process_test_set_ready`
  / `process_test_set_running`. `tests/unit/test_process_lifecycle.c` has two
  layers over that. Contract cases drive each transition directly and own the
  per-branch coverage; they state the interleaving as a starting state because
  every production caller filters its target's state first, so the window is
  unreachable from outside `process.c`. A pthread soak (one scheduler loop per CPU,
  a killer on the last) at 2, 4 and 8 CPUs then proves the real interleaving is
  survived, asserting the refusal counters' SUM is non-zero so a run that never
  entered the window fails instead of passing vacuously. That assertion runs from
  width 4 up and is reported rather than asserted at width 2, which spawns no
  dispatcher thread of its own (the soak thread is the only dispatcher and also
  owns every spawn, kill and reap) and produced 0-9 refusals against 76-110 at the
  wider arms. With the guards restored the suite aborts at every width.
- A dispatch holds raw pointers to a thread SLOT and a process SLOT across
  `process_schedule_once_impl` — through the switch AND through the result
  handling that follows — and reads `time_slice_ticks`, `kstack_top` and
  `worker_entry` only after dropping the queue lock. `thread_t::dispatch_ref` is
  what makes those slots un-recyclable for that whole window: a tri-state
  single-owner claim (`THREAD_SLOT_FREE`/`DISPATCH`/`FROZEN`) that the dispatcher,
  `thread_reset_slot` and `sched_sweep_owed_enqueues` all contest by CAS from
  FREE, so exactly one owns the slot and the losers back off.
- Every path that takes that claim hands it back, including the ones that refuse
  to act. `thread_reset_slot` CASes FREE -> FROZEN and then re-reads the thread's
  state, refusing to tear down a RUNNING thread and refusing again if the state CAS
  loses; both restore FREE before returning. FROZEN is unrecoverable if leaked --
  every contender CASes from FREE, so a leaked FROZEN makes both the retry the
  refusal promises and every later dispatch of that thread fail the claim rather
  than the check, costing a slot out of a fixed-size table and stranding the thread
  it declined to free. Reachable from `thread_reap_owner_pass`, which resets every
  slot of the owner whatever its state.
- The dispatch's own claim failure is the mirror case and is COUNTED, not silent:
  `SCHED_DEBUG_DISPATCH_DROPPED_SLOT_LOST` when the CAS loses and
  `SCHED_DEBUG_DISPATCH_DROPPED_STEAL_REAPED` when a stolen thread's owner is gone.
  Both exits run after a picker has already unlinked the thread and released
  `on_rq`, so they leave a thread that is off every run queue. The `slot claim
  lost` report carries the OBSERVED claim value, which separates a racing dispatch
  (DISPATCH) from a reaper (FROZEN), and the two are treated differently: a lost
  claim held by another DISPATCH publishes an owed-enqueue claim
  (`sched_owe_enqueue_for_dropped_pick`) so the holder or an idle CPU's
  `sched_sweep_owed_enqueues` re-links the thread, while a FROZEN slot is a
  teardown whose thread is meant to end unqueued. Publishing the debt rather than
  linking is required: the holder is still writing that thread's context.
  Dropping without either was the live-owner strand behind the whole-session
  wedge, reproducible on linux x86_64 under both MTTCG and single-threaded TCG.
- A CAS, not a test-then-act, because the two sides share no lock: the dispatcher
  claims after `cpu_sched_pick_next` has dropped the queue lock, and the reaper
  holds only the thread table lock. `process_reap_claim` additionally refuses while
  any thread of the process is claimed, via one locked pass
  (`thread_owner_has_active_dispatch`) — the ordinal accessors drop the table lock
  between calls, so an index walk can have entries shift under it and miss the very
  thread it is checking for.
- A CLAIM, not a state test, and that is the load-bearing part. The thread's state
  legitimately changes several times inside the window (READY → RUNNING → ZOMBIE
  for a thread that exits), so every state-based guard covers only a piece of it
  and the recycle lands in the rest. Four such guards were tried first and each
  left a residue; they remain as cheap early rejects (`NEW->RUNNING` is not a legal
  process transition, and the dispatcher re-validates `(tid, owner_pid)` after its
  claim) but the claim is what closes the window.
- Promotions to READY go through `thread_wake_if_blocked`, and its result is
  deliberately IGNORED. Only the DEMOTION is avoided, and what it costs is
  specific: `THREAD_STATE_RUNNING` *is* the exclusive dispatch claim
  (`cpu_sched_claim_for_dispatch` is a READY→RUNNING CAS), so writing READY over
  it re-arms the claim and a second CPU can win it on a thread that is already
  executing. Between that claim and the publication of
  `cpu_local()->current_thread` the RUNNING state is the only record that the
  thread is spoken for, so `sched_enqueue_thread`'s holder scan cannot see it and
  only its `state != READY` skip keeps an executing thread out of a ready queue.
  Pinned by "the dispatch claim survived the promotion" in
  `tests/unit/test_process_lifecycle.c`, which fails four ways against an
  unconditional promotion. `thread_set_state` is not used for the promotion
  because a BLOCKED target must have `block_reason` cleared with the state, which
  a bare state CAS does not do, and a READY thread still carrying the reason it
  blocked for is put straight back to sleep by the wait paths.
- Reporting the promotion's result to the caller is WRONG and was reverted twice
  for the same reason, so it is worth stating as a rule: `process_set_ready`
  answers "may this owner's thread be made runnable" (an owner question, about
  `exiting`/ZOMBIE), never "did this call change the thread's state". Gating
  `sched_wake_claim_enqueue` on the latter drops wakes aimed at a thread that is
  executing right now — that handshake exists precisely to hand such an enqueue to
  the target's own completion path. Both regressions wedged the boot with the CLI
  never seeing typed input, and both passed every local gate.
- A wake that defers its enqueue leaves a CLAIM, never only a READY mark.
  `sched_wake_thread`'s arm for "the completion path owns the enqueue" publishes
  `sched_owe_enqueue` alongside the mark, because that ownership holds only until
  the completion path makes its decision: it clears `blocking_transition`, takes
  the token, reads the state, sees BLOCKED and correctly declines to enqueue a
  blocked thread. A mark landing after that read is seen by nobody, and the thread
  is then READY on no run queue with no token and no debt -- unrecoverable, since
  `sched_sweep_owed_enqueues` is gated on the global debt counter that a thread
  with no debt never enters. The enqueue-current path in `cpu_sched_enqueue` has
  always published a claim for the same reason.
- A claim consumer validates BEFORE taking the claim, never after.
  `sched_take_owed_enqueue` is documented as consuming the claim "returning 1 to
  the single caller that owns the enqueue", so a caller that takes ownership and
  then declines has absorbed a wake: the debt is gone, `g_enqueue_owed_count` has
  been decremented, and `sched_sweep_owed_enqueues` -- gated on that counter -- can
  no longer find the thread. `sched_settle_deferred_enqueue` therefore reads the
  state first; it runs the instant a dispatch ends, where transient states are
  most likely. The sweep still takes before validating, and it runs on EVERY
  iteration of the scheduler loop rather than only on an idle CPU, so it retires a
  merely-BLOCKED thread's debt on the next iteration of the same loop -- keeping
  the claim in the settle path is correct but is not by itself a fix for a lost
  hand-off.
- The stall dump carries the two fields that diagnosed that: `owed=` on every
  thread line, and `ready_by=` (resolved to a symbol) for a stranded thread, which
  names whoever last promoted it. `SCHED_DEBUG_DISPATCH_LEFT_STRANDED` reports a
  dispatch ending with its thread READY, unqueued, owed nothing and its owner
  live, on EVERY exit rather than only the aborting ones. It samples at
  `dispatch_done` and so over-reports a promote-then-enqueue crossing CPUs; the
  authoritative signal is a `[diag]!` strand persisting across all dump samples
  with `disp` frozen.
- `ready_by=` names the promoter but structurally cannot say why the thread is on
  no run queue, so the dump also carries per-thread run-queue forensics for a
  strand: `enq=` (the outcome of the last enqueue attempt), `links=` (times the
  thread was actually linked), `unlink=` (who last released `on_rq`) and `enq_by=`
  (the call site of that attempt, carried in through `cpu_sched_enqueue_from`).
  They separate the only two histories that reach a stranded thread: it was linked
  and a picker's caller dropped it (`links>0`, `unlink=pick_next`/`steal`), or it
  was never linked because a guard declined (`enq=skip:*`, naming which guard;
  `links=0`, which the first history cannot reach). Diagnostic only -- relaxed
  atomics, read only by the dump, scrubbed with the slot.
- Every scheduler tripwire's running total is printed on one line
  (`[diag] sched counters:`), including the zeros. The per-event reports rate-limit
  to powers of two, so an absent log line is not evidence the event did not fire;
  the counters are the only honest negative and several wrong conclusions have been
  drawn from the log's silence.
- `proc->exiting`, `proc->thread_count`, `proc->live_thread_count` and the
  scheduler's progress diagnostics are read and written cross-CPU, so each has one
  atomic protocol rather than a mix. `live_thread_count` reaching zero gates
  `process_mark_exited`, so a lost update marks a process exited early or never;
  the `if (c > 0) c--` those sites used was both non-atomic and a check-then-act,
  and is now a saturating CAS loop.
- A refused free is reported, not discarded. `thread_reap` returns whether the slot
  was released and `thread_reap_owner` returns how many it could not, retrying the
  short window where a CPU claims a thread of an already-ZOMBIE owner and then
  loses at `process_set_running`. The detached-thread reap in the result handler is
  deferred past the claim release, because it targets the very thread that dispatch
  holds. A refused process reap records `reap_requested`, and the dispatch that
  caused it retries after releasing — armed as soon as `proc` is known, so early
  exits do not skip it.
- `test_process_lifecycle` therefore serialises nothing: spawn, kill and reap all
  run concurrently with every dispatcher. 0/15 runs abort per width at 8 and 16
  CPUs and 0/20 at 2, 4 and 8, with `spawn_retries=0`, including five concurrent
  instances on a 10-core host. Disabling both lifetime guards returns 2/12 aborts
  at 16 CPUs — they are load-bearing, but now as defence in depth over exposure the
  CAS claim and the promotion fixes independently closed.

### Build, Configuration, and Validation

- Default configuration: single CPU, on every architecture. WARP is the only
  WASM runtime: a WARP guest runs at CPL=3 and is preempted like any other
  thread (architecture/11, *Which Workloads Reach Ring 3*). Pin an architecture
  and CPU topology by seeding the build directory from
  `configs/<arch>_warp_{single,smp}_defconfig`
  (`./configure out/<dir> configs/<name>_defconfig`); a bare
  `./configure out/<dir>` seeds from `configs/wasmos_defconfig`. The build directory's own
  `.config` is authoritative after the first configure — see
  `skills/wasmos-build-and-run`. SMP is separately gated by `WASMOS_SMP`, which
  `depends on WASMOS_IRQ_IOAPIC` in `Kconfig`.
- **Runtimes.** WARP (JIT and AOT) is the only WASM runtime; the wasm3
  interpreter left the tree with #516. CI builds and boots every defconfig and
  runs every QEMU battery under `x86_64_warp_smp` and `aarch64_warp_smp`
  (`tests/batteries.json`, `arches[].runtimes`, bare defconfig names).
  Host-side conformance checking against a reference runtime is #977.
- **Kernel optimization level** (#1284): the `WASMOS_KERNEL_OPT_O0/_O1/_O2/_OS`
  choice in the Kernel menu sets the level of every C and C++ object in
  `kernel.elf`; the default is `-O2` (`-O0` is the GDB build). Kernel C/C++
  and the WARP glue are `-mgeneral-regs-only` at every level; vendored WARP
  (`kernel-warp-lib`) keeps FP/SIMD registers for its explicit `f32`/`f64`
  values only (`-mno-implicit-float`); all kernel C/C++ is
  `-fno-strict-aliasing`. Measured against `-O0` on the same tree: aarch64
  `kernel.elf` text 1.73 MB to 1.14 MB (x86_64 1.64 MB to 1.24 MB); aarch64
  HVF boot to the first shell prompt about 1.45 s to 0.6 s, the
  runtime-and-dylink battery about 122 s to 80 s; x86_64 TCG boot to the
  prompt about 17 s to 5-7 s; x86_64 KVM boot is not CPU-bound (2.2-2.4 s to
  1.9-2.2 s). The kernel's `memcpy`/`memset` are still the C loops; porting
  WARP's copy loops is the rest of #1284.
- **Zig toolchain: 0.17.x** (#562), the release CI pins (`ZIG_VERSION`, 0.17.1).
  `configure` refuses another series (`ZIG_SERIES` in
  `scripts/buildgen/toolchains.py`); `--zig <path>` selects an installation.
  Zig 0.17 has no `@cImport`: a native Zig service's C declarations come from a
  build-time `zig translate-c` step (`translate_c` / `native_libsys_modules` in
  `scripts/buildgen/wasmos_rules.py`) that translates one umbrella header per
  module for that module's own target, so host tests and guest objects each get
  layouts for the target they run on. Zig guests build for `*-freestanding`,
  where std has no OS layer; `src/libc/zig/wasmos_io.zig` is WASMOS's `std.Io`
  (#563). A guest that declares its `std_options`, `std_options_debug_io` and
  `panic` from it gets `std.log` (one line per console write, `[scope] text`),
  `std.debug.print`, a console `std.Io.Writer` and a panic that prints
  `panic: <msg>` before it traps (`@panic` and `std.debug.panic`: ReleaseSmall
  compiles std's safety checks out). The console is not a terminal; any
  operation that opens, looks up or spawns something returns
  `std.Io.failing`'s error. volume-manager is the first user; the other `driver.Line` users
  are #573, native ring-3 services #574, and clock and files are still #563.
- **There is no "ring-3 isolation" configuration.** The only ring-3 Kconfig
  options are `WASMOS_RING3_SMOKE` and `WASMOS_RING3_THREAD_LIFECYCLE_SMOKE`,
  both test probes and both `=n` in the shipped defconfigs. Ring 3 is entered
  per workload, not per build: WARP guests run at CPL=3. See
  `architecture/11` *Which Workloads Reach Ring 3* for the entry paths and what
  follows from them.
- WARP QEMU CPU model: the run/test QEMU commands pass `-cpu max`
  (`scripts/system/BUILD.py` for `run-qemu*`; also in `scripts/qemu_test_framework.py`).
  WARP's single-pass JIT emits modern x86-64 instructions unconditionally (e.g.
  `POPCNT`/`LZCNT`/`TZCNT` for wasm `i32.popcnt`/`clz`/`ctz`) with no CPUID
  guard, so the default `qemu64` model faults them with `#UD`.
- Recent baseline: single-CPU and SMP builds boot through `init` to the CLI/halt path;
  the build uses AOT payloads for internal non-native modules (the tree's
  architecture) and for the AOT examples, which ship fat (`.wap` v14: one
  binary per architecture, `aot = "all"`, each tagged with its ELF machine and
  the host-call table it was compiled against, `WASMOS_HOSTCALL_ABI_TAG`), and
  JIT for the rest; a package without a binary for the running architecture,
  or whose binary names another host-call table, starts from bytecode.
- Packages are `.wap` v14 (#523): an asset table after the mem hints carries
  an app's `app.manifest` (deterministic CBOR, TinyCBOR in `libs/tinycbor`)
  and its icons, signature-covered and never interpreted by the kernel; the
  GUI apps (explorer, terminal, calculator, doom, tetris, minesweeper,
  workbench, gfx_smoke) set `WANTS_GUI` (`1 << 7`), which nothing enforces yet
  (#535). The layout has one definition, `src/drivers/include/wasmos_wap_format.h`;
  guests read assets and manifests through libsys `wasmos/wap_meta.h`
  (`-ltinycbor`). `tests/unit/test_wasmos_app_assets.c`,
  `tests/unit/test_wap_meta.c` (RFC 8949 Appendix A vectors) and
  `tests/test_make_wasmos_app_manifest.py` cover the parser, the reader and the
  packer.
- SVG icons (#524): libui draws `UI_ICON_SVG_BIT` icons through the opt-in
  `wasmos/libui_svg.h` (nanosvg, `libs/nanosvg` subtree, SDK `-lnanosvg`):
  `ui_icon_register_svg` parses once, each size is rasterized once, tinted
  (`UI_SVG_TINT`) or in the SVG's own colors; errors are the `ui` domain
  (`SVG_INVALID`, `ICON_UNKNOWN`). The packer parses every SVG icon with
  nanosvg and refuses one using an element nanosvg does not draw.
  `tests/unit/test_libui_svg.c` covers registration and drawing. Every app
  with an `[app]` table ships an icon (`icons/<app>.svg` beside its
  manifest: player, explorer, terminal, workbench, calculator, minesweeper,
  tetris, doom), one full-color set drawn for nanosvg; an icon a manifest
  names is an input of its `.wap`, so editing it repacks the
  app.
- TinyVG icons (#528): `src/shared/tinyvg` (own C, over nanosvg's image)
  decodes TinyVG revision 1.0 into a nanosvg image and encodes a parsed SVG
  as TinyVG when TinyVG draws it the same (refusing, with the reason, dashed
  strokes, more than two gradient stops, corners without round joins, non-zero
  fills that differ from even-odd, elliptical radial gradients and the like;
  accepted differences are the format's linear-light gradients and, in the
  reference renderer only, linear-light compositing of translucent shapes, up
  to about 30 levels lighter; the SDK's own parser and renderer were run on all
  12 converted icons). libui:
  `ui_icon_register_tvg` and `ui_icon_register_asset` (SDK `-ltinyvg`), error
  `ui.TVG_INVALID`. The packer validates `.tvg` icons and packs every SVG icon
  it can convert as TinyVG (`<name>.tvg`); `make_wasmos_app --svg2tvg`
  converts one, and the workbench's desktop icons are converted at build time.
  All 12 shipped icons convert (40-80 % smaller). `tests/unit/test_tinyvg.c`
  (plus an ASan arm) checks the decoder against the reference renderer's
  renders of the TinyVG example files (`tests/unit/fixtures/tinyvg`, MIT) with
  negative controls, round-trips every shipped icon against nanosvg's render
  of its SVG, and covers decoder and encoder refusals.
- Workbench Applications menu (#525): the bar is `WasmOS | Applications |
  Windows | clock` ("Apps", the running windows, is now "Windows"). The
  workbench scans `APP_PATH` (exported by `sysinit.rc`) asynchronously for
  packages with launchers and lists them by category with their icons
  (`ui_menu_item_set_icon`); selecting one starts it detached with its
  launcher's arguments. It serves the same catalog as the `workbench` service
  (`WORKBENCH_IPC_LIST_REQ` / `LAUNCH_REQ`, error domain `workbench`), which
  the `apps` utility uses (`apps`, `apps run NAME`). Tests:
  `tests/unit/test_workbench_catalog.c`, the menu-icon case of
  `test_libui_svg.c`, and `tests/test_workbench_apps.py` (lists the
  `launch_probe` fixture, not `hello_c`; starts it with its launcher's
  arguments; starts the terminal, for which the workbench now holds the
  shell's capabilities, #551; refuses an unknown name). Windows-menu icons
  wait for #529. libui: activating an entry in a submenu closes the whole
  menu (#549), and losing focus with only a previewed submenu open dismisses
  the menu (#550).
- Workbench launches for other processes (#557): a package declaring more than
  `ipc.basic`/`dma.buffer` is started for a requester that holds neither
  `spawn.grant` nor every kind it declares only after the user's Start in a
  system-modal question window (a second libui window on the workbench's one
  loop, `ui_app_t`); every start is a watched spawn bounded by the declared
  kinds (`SPAWN_WATCH_FLAG_CAP_LIMIT`). LAUNCH takes a path
  (`WASMOS_WORKBENCH_LAUNCH_PATH`, request v2); the explorer hands every
  package it opens to the workbench; `apps` declares the shell's kinds.
  `tests/test_workbench_launch_confirm.py` (`examples/c/launch_request`).
  TODO: the question window opens where the compositor places a new window,
  not centred on the display.
- Desktop (#526): the compositor's bottom layer (`GFX_WINDOW_FLAG_BOTTOM`,
  bit 8: z 0, never raised, its first frame takes no focus, refused with
  `TOPMOST`/`SYSTEM_MODAL`; layer windows stack by window id, newest above, in
  painting and hit-testing alike) and the workbench's desktop on it (a third
  window on its loop, `ui_app_open_desktop`): Computer, User files, then
  `/user/desktop` (folders, files; the user volume ships the folder), listed
  by the workbench's scan (`APP_SCAN_DESKTOP`), opened with a double click or
  Enter. libui canvases hear pointer gestures
  (`ui_component_set_canvas_pointer`). Tests: `tests/test_desktop.py`
  (`examples/c/desktop_layer`), the desktop cases of
  `tests/unit/test_workbench_scan.c`. The desktop keeps its size across a display mode
  change (#594); no context menu, rename, delete or drag (#591, #592), no
  trash (#593). The compositor drops an event or a reply whose endpoint is
  gone instead of retrying it, which held up every client's input (#590).
- Opening documents (#527, first part): the workbench's catalog holds the
  extensions every app manifest of the search path claims (`documents`,
  launchers or not); the apps that open a path come editors before viewers,
  then by name (asked of the app registry since its sixth part). A double click on a file in the
  explorer or on the desktop starts the first on it, the file's path its one
  argument; the explorer's fixed sound-file rule is gone (the player claims
  them). Tests: `tests/test_workbench_open.py` (`examples/c/open_probe`;
  `launch_probe` claims `.lpd`), `test_desktop.py` d, the document cases of
  `tests/unit/test_workbench_catalog.c`.
- Explorer package rows (#527, second part): a `.wap` row shows the package's
  own icon and its manifest's display_name. After the sizes, the explorer
  reads each listed package's header and asset table itself (OPEN, READs of
  one transfer buffer each, CLOSE; libsys `wap_meta.h`), registers the icon
  with its window once per package and icon (libui_svg), and keeps rows in
  file-name order; a request of the user's closes the package being read
  first. `-vv` reports each relabeled row and when all are read (`-v` stays
  silent about packages: a window's late output would land in a command a
  test is typing). Test: `tests/test_explorer.py` (launch_probe).
- Explorer context menu (#527, third part): a right click on a row opens a
  menu at the pointer, "Open" (what a double click does) and, for a file
  apps claim, "Open with" listing every one (the OPENERS answer, in its
  order); the one chosen is started on the file. libui's context menu
  (`ui_menu_popup`) places a detached MENU_ITEM's popup at a window point,
  learning the window's screen position from the compositor's
  `GFX_IPC_GET_WINDOW_POSITION` (0x21E) and keeping popups on the display;
  `ui_component_remove_children` rebuilds a menu's entries and frees their
  slots (the workbench uses it for its Windows and Applications menus).
  `-vv` also reports where each row and each popup is on screen. Tests:
  `tests/test_desktop.py` e (pointer: right click, Open with, launch_probe),
  the context-menu cases of `tests/unit/test_libui_window.c`. The desktop's
  own context menu (#591) is still to come.
- Package assets of running processes (#529): `PROC_IPC_APP_ASSET` (0x217)
  copies an asset of a running process's package -- its `app.manifest`, or the
  icon the manifest names -- verbatim into a buffer the caller owns. The
  process manager answers from the package each slot keeps until the reap,
  under its apps lock, and never decodes it. libsys `wasmos/app_asset.h`
  builds and reads the request. The workbench's Windows menu names each group
  by its app's display name, with its icon. Tests: `tests/test_app_assets.py`
  (`open_probe asset`, the calculator, the explorer as "File Explorer"),
  `test_wasmos_app_assets` (lookup). `ps` and `lsipc` still show process names
  (#615).
- Package trust ahead of a start (#530, first part): `PROC_IPC_APP_VERIFY`
  (0x218) has the process manager read the package at a path and judge it
  with `wasmos_app_trust`, without starting it or logging a start's refusal; the reply
  carries the trust level (`APP_TRUST_*`, now in `abi/constants.yaml`), the
  size and the key id the signature names. libsys `wasmos/app_verify.h`.
  Tests: `tests/test_app_verify.py` (system, publisher, unsigned, altered,
  allowed with `trust allow`, unreadable, not a package, malformed requests).
  The app registry, which will ask it once per installed package, is next.
- Trust badges in libui (#530, second part): `UI_BADGE_UNVERIFIED` (amber
  open padlock) and `UI_BADGE_ALTERED` (red padlock struck through), drawn
  over an icon's corner (`ui_draw_icon_badged`, row views) or at a menu row's
  right end. Host tests in `test_libui_style`.
- App registry (#530, third part): the `appreg` service (class `apps`) lists
  the launchers of `APP_PATH` and `/user/apps`, verifies every package on
  each pass (`PROC_IPC_APP_VERIFY`, no stored results) and lists an unverified
  package that claims a verified app's name under its file name.
  `APPREG_IPC_LIST_REQ` / `APPREG_IPC_REFRESH_REQ`; the `pkg` utility (`list`,
  `refresh`). Tests: `tests/test_app_registry.py` (trust per package, the
  naming rule, a refresh seeing `trust allow`).
- App registry installs (#530, fourth part): `APPREG_IPC_INSTALL_REQ` copies a
  package into `/user/apps` (to `<name>.part`, verified, renamed into place;
  an altered package is refused) and `APPREG_IPC_REMOVE_REQ` unlinks one, both
  gated by the new capability kind `apps.install` (18, follows the requester;
  held by the console shell, vt, terminal, workbench and `apps`). `pkg install
  <absolute path>` / `pkg remove <file>`. Tests: `tests/test_pkg_install.py`
  (unsigned and publisher installs, the altered refusal leaving no `.part`, a
  sender without `apps.install` refused, remove and NOT_INSTALLED, an install
  surviving a restart on its own `/user` image), `test_capability` (the kind by
  name, follows the requester, system key only).
- App registry icons, openers and watchers (#530, fifth part): LIST records
  carry the launcher's icon; `APPREG_IPC_OPENERS_REQ` lists the packages that
  open a file name, with their trust; the naming rule also renames an
  unverified package's document records and withholds an unverified entry's
  icon when the entry is renamed or the icon is a verified app's
  (`WASMOS_APPREG_ENTRY_ICON_WITHHELD`); packages that only open documents are
  verified too. `APPREG_IPC_WATCH_REQ` / `APPREG_IPC_CHANGED` tell watchers of
  each new generation. The first pass waits for `/user`
  (`FSMGR_IPC_MOUNT_WAIT_REQ`, at most 5 s), and a later mount of `/user` starts
  one more pass. `pkg openers <file>`, `pkg watch`. Tests:
  `tests/test_app_registry.py` (icons served and withheld, openers renamed, a
  watcher told of an install), `test_appreg_names` (icons, document records).
  Not yet: a trust change starting a pass (#630).
- App registry clients (#530, sixth part): the workbench watches the registry
  and builds its Applications menu from the registry's LIST (its own scan is
  the fallback without `appreg`), with the open padlock on unverified entries
  and the crossed-out one on altered ones; its start question names an
  unverified publisher. The desktop and the explorer ask the registry's
  OPENERS which app opens a document; `WORKBENCH_IPC_OPENERS_REQ` is retired.
  Tests: `tests/test_workbench_launch_confirm.py` (badges, the unverified
  question; `reg_privileged.wap`), `test_workbench_open.py` (`open_probe`
  through the registry), the registry-record cases of
  `tests/unit/test_workbench_catalog.c`. Not yet: the explorer's Kind and
  badges for packages, desktop badges, the `apps` utility on the registry.
- App registry describes (#530, seventh part): `APPREG_IPC_DESCRIBE_REQ` tells
  of any package file -- read, verified afresh (no cache; an identity-keyed
  one is #640) and held to the naming rule -- as one LIST record; `pkg
  describe <path>`. The explorer describes each package row and marks an
  unverified one with the open padlock and "Package (unverified)", an
  altered one with the crossed-out padlock and "Package (altered)",
  under the renamed name and without a withheld icon. Tests:
  `tests/test_app_registry.py` (describe: publisher, renamed, altered,
  packages the listing does not hold, NOT_A_PACKAGE), `test_explorer.py`
  (marked rows), `test_appreg_names` (a described package).
- App registry on the desktop (#530, eighth part): the workbench's desktop
  has the registry describe each package when it appears and whenever the
  registry's listing changes, and badges it as the explorer does (open or
  crossed-out padlock, renamed under its file name, withheld icon; error
  answers fail closed). `.wap` matches in any case on the desktop and in the
  scan. The explorer's Kind reads "Package (unverified)" / "Package
  (altered)". `open_probe copy` places a package for a test. Test:
  `tests/test_desktop.py` (`test_f`: unsigned+renamed, altered, a file the
  registry cannot describe).
- App catalog (#974): the build signs a catalog of the packages it installs
  in `APP_PATH` (`make_wasmos_app --catalog`, `/boot/system/apps.catalog`,
  kind 1 of the new signed-file container), and the registry's passes before
  the first refresh list those packages from it -- prefix, trust and key id --
  without opening or verifying them (catalogued `invalid` packages are still
  verified). The kernel hands a signed file's verified payload over through
  `PROC_IPC_SIGNED_FILE_READ`. A start of a package shown as verified carries
  `SPAWN_WATCH_FLAG_VERIFIED`; the PM refuses it as `proc_spawn.NOT_VERIFIED`
  when the package no longer verifies as system or publisher, and the
  workbench describes it afresh and asks the user again. Tests:
  `test_signed_file`, `test_appreg_catalog`, the lookup case of
  `test_workbench_scan`, `tests/test_make_wasmos_app_catalog.py`,
  `tests/test_app_catalog.py` (a package replaced after the build: catalog
  listing, the workbench asking again, a refresh showing `invalid`),
  `tests/test_spawn_refusal.py` (`--verified`).
- Primary regression gates: `run-kernel-unit-tests`, `run-qemu-test`,
  `run-qemu-cli-test`, `run-qemu-ring3-test`, and (when applicable)
  `run-qemu-ring3-threading-test`. Never run QEMU integration targets in
  parallel because they share `<build-dir>/esp`.
- `run-kernel-unit-tests` fails a hang by name (#167). Every case run through
  `tests/unit/test_shuffle.h` (its runners, or `wasmos_test_case_begin/end` in
  a suite with its own table) is bounded by `WASMOS_TEST_CASE_TIMEOUT`
  (default 120 s; 0 disables it). A case past the bound prints `TIMEOUT <case>`
  and the replay seed, and exits 124. The watchdog is SIGALRM, or a thread in
  TSan builds, where Linux TSan defers the signal past a spinning case. Each
  gate step runs under a 600 s backstop (`scripts/run_bounded_steps.py`) that
  kills the step's process group and names its command. The 33 suites outside
  `test_shuffle.h` get only the backstop (#964). Test:
  `tests/unit/test_case_timeout.c` (plain and TSan arms).
- `phys_map` maps firmware ACPI table memory into the caller's linear memory:
  a page remap into the pinned arena, never a copy, at an offset
  the kernel picks; a range inside a window the process holds resolves to it.
  It requires `mmio.map` (`kernel.NOT_AUTHORIZED`) and refuses any byte outside
  the firmware's EfiACPIReclaimMemory/EfiACPIMemoryNVS extents
  (`kernel.PHYS_NOT_FIRMWARE`), so system RAM and device memory never reach a
  guest. Windows live until reap; under WARP reap unmaps them from the
  linear-memory slot before its decommit (`tests/test_phys_map.py`). An
  arena user's `initial_memory` must reach past 2 MiB under WARP (acpi-bus:
  4 MiB).
- A PCI driver is granted the device's interrupt hint, ISA lines 14 and 15
  only for an IDE controller in compatibility mode (`dm_pci_irqs`), and no
  interrupt otherwise; arm64 virtio drivers are granted none.
- WARP ring 3: a host call whose guest pointer lies past the module's live
  linear memory grows it through `warp_mem`, which then re-publishes the
  ring-3 view, so the guest reads the bytes the call wrote instead of faulting
  on a committed but unmapped page (`tests/test_linmem_host_write.py`).
- Multi-threaded ring-3 processes: a trap from user mode lands on the
  dispatched thread's own kernel stack (`kstack_top`; the process stack for a
  main thread), so a thread blocked in a syscall keeps its frame while a sibling
  enters the kernel. The native thread trampoline (`wasmos_thread_bootstrap`,
  `wasmos/thread_native.h`) is naked and takes the start record from the
  incoming stack pointer. The ring-3 probe blobs are position-independent
  (`-fPIE`), `_start` is their first byte (`.text.start`), and their `.bss`
  starts on the page after the code, which the loader maps zeroed and
  read+write. `run-qemu-ring3-threading-test` requires
  `[test] ring3 thread start record ok`, which only the lifecycle probe emits,
  and it passes on x86_64 and aarch64.
- Every QEMU battery runs under each configuration of `arches[].runtimes` in
  `tests/batteries.json`, and each cell asserts the runtime it linked from the
  boot marker.
- CI tells a broken test from a known flaky one. Each battery job runs its tests
  through `scripts/unittest_results.py` (`WASMOS_TEST_RESULTS`), which writes
  every outcome as JSON, and `scripts/ci_test_report.py` decides the job from
  it: a failure of a test marked `@flaky(issue=N)` (`qemu_test_framework`) is a
  yellow warning naming its issue and does not fail the job; any other failure,
  a missing results file, or a failed run with nothing recorded is red. The
  marker changes nothing about how a test runs; see
  `skills/wasmos-integration-test`, "Known flaky tests".
- Target architecture is a Kconfig choice (`WASMOS_ARCH_X86_64` /
  `WASMOS_ARCH_AARCH64`); `ARCHES` in `scripts/buildgen/toolchains.py` holds
  every per-architecture build and QEMU value. aarch64
  (`aarch64_warp_{single,smp}_defconfig`, QEMU `virt` with GICv3, HVF
  locally and TCG in CI) boots to the CLI under WARP (AOT and JIT), on one core or on four with the
  secondaries started through PSCI `CPU_ON`, and runs every QEMU battery on the
  SMP configuration, in CI on an aarch64-linux runner; `run-qemu-test` and
  `run-qemu-ring3-threading-test` pass. It drives: EL0/EL1 with `svc` syscalls,
  with every synchronous exception from EL0 ending only the faulting process
  (exit -11, `PROC_EXIT_REASON_FAULTED`; `tests/test_el0_faults.py`; an SError
  from EL0 still panics),
  TTBR0/TTBR1 paging with the x86_64 slot geometry, GICv3 SPIs, MSI/MSI-X
  through the ITS, PCIe through ECAM, ACPI devices plus a board table, the
  PL011 console, virtio-blk as the boot disk, virtio-net, -rng, -console, the
  clock (below), the display and input (below), and PSCI power-off. The design
  is [architecture/38-aarch64-platform.md](architecture/38-aarch64-platform.md);
  a framebuffer for firmware without a GOP is open
  (#399). The SMP scheduler stress gate
  (`run-qemu-sched-stress-test`) passes on aarch64 SMP under HVF (25 of 25
  runs) and runs in CI's `defconfig` job on the arm64 runner. A panic stops
  the other CPUs with a Group 0 SGI taken as an FIQ, so a CPU spinning with IRQs
  masked is captured as on x86_64 (`test_kpanic_stop`).
- A diagnosis request prints every CPU's frame and frame-pointer backtrace as
  one `[diag] cpu backtraces` block before the thread table, and the machine
  runs on (#993; [architecture/25-diagnostics-status.md](architecture/25-diagnostics-status.md)).
  On aarch64 the request is a byte on the diagnosis doorbell, a second PL011
  the kernel owns (`debug.diag_doorbell`), taken as a Group 0 FIQ; the boot CPU
  asks the others with the Group 0 SGI 2. On x86_64 it is the monitor NMI,
  which reaches CPU 0, and the fan-out is an NMI to each other CPU, accounted
  apart from TLB shootdowns. The harness's stall dump uses the doorbell on
  aarch64. The process manager refuses a driver grant of the doorbell's page or
  line, so device-manager leaves the second `ARMH0011` alone. `test_diag_dump`
  checks a CPU spinning with IRQs masked is captured; it passes under HVF with
  four CPUs. Where Group 0 is the secure world's (#382) the doorbell and SGI are
  IRQs and a masked CPU does not answer. QEMU 8.2's `virt` has no second PL011:
  the kernel boots without a doorbell when none answers, the harness probes the
  binary and leaves it out, and `test_diag_dump` skips there -- in every hosted
  aarch64 CI job (#1026).
- The diagnosis dump and the panic dump share `backtrace_interrupted`. A CPU
  interrupted where its function has no linked frame record (entry, a
  shrink-wrapped early exit, the epilogue, a tail call, an aarch64 leaf) still
  names its caller. On x86_64 the walker takes `[sp+8]` when `[sp]` is the saved
  frame pointer, else `[sp]` when a call instruction ends there (#1308,
  `test_backtrace`). On aarch64 it takes LR, which the FIQ and IRQ handlers
  pass, when a `bl`/`blr` ends there in a function other than pc's and the
  record at x29 does not already hold it (#1310, `test_backtrace_aarch64`). An
  aarch64 kernel fault records its exception frame as the panicking CPU's
  context, so its dump entry and backtrace start at the faulting instruction,
  as on x86_64 (#1316, `test_exception_dump`).
- A diagnosis request that reaches the panicking CPU is ignored and counted in
  the dump (`diagnosis requests ignored during the panic`); on x86_64 such an
  NMI returns the panicker to its dump (#1037,
  `debug.kpanic_stop_test=3`). A spawn whose grants name the doorbell is refused
  `GRANT_NOT_AUTHORIZED` before `KERNEL_OWNED_DEVICE` (#1038).
  `proc_pm.KERNEL_OWNED_DEVICE` is code 54, appended; the generator refuses an
  IDL that renumbers an assigned code (`abi/errors.lock`, #1036).
- Under HVF the GICv3 redistributor's `GICR_TYPER` is read with one 64-bit
  access: 32-bit halves read 0 there, so no secondary CPU started and every HVF
  SMP boot ran on one CPU (#998).
- The aarch64 GIC is a GICv3 or a GICv2 behind one interface
  (`gic_aarch64.h`): the front end picks the backend at boot from the MADT's
  GICD version, else `GICD_PIDR2.ArchRev`, so one image boots QEMU `virt` with
  `gic-version=3` or `gic-version=2` (`WASMOS_QEMU_GIC_VERSION=2` in the
  harness). On a GICv2 the CPU interface is the memory-mapped `GICC`, SGIs go
  through `GICD_SGIR` and SPIs target the boot CPU through `GICD_ITARGETSR`;
  at most eight CPUs start. MSI and MSI-X go through the GICv2m frame the
  MADT names (an SPI per vector, written to `MSI_SETSPI_NS`), so the virtio
  drivers bind MSI-X there as on the ITS. The panic stop is a Group 0 FIQ there
  too (`GICC_CTLR.FIQEn`) when the kernel owns the interrupt groups, which
  `test_kpanic_stop` passes on under TCG with four CPUs. CI's
  `aarch64_warp_smp` job boots `run-qemu-test` on a GICv2, and
  `test_aarch64_firmware_discovery.Gicv2Test` covers the backend choice, SMP
  and MSI-X there (skipped under HVF, which has no GICv2).
- The aarch64 MSI controller is the one the MADT describes, independent of
  the GIC version (#1196): the ITS on a GICv3 that has one, else the GICv2m
  frame. QEMU `virt` under HVF is a GICv3 with a GICv2m frame and no ITS, so
  HVF boots bind MSI-X through the frame (`[gicv2m] ready`) where they fell
  back to INTx before. `test_msi_aarch64` covers the choice on the host;
  `test_aarch64_firmware_discovery.Gicv3Gicv2mTest` boots
  `gic-version=3,msi=gicv2m` and is skipped where QEMU's `virt` has no `msi=`
  property (CI's QEMU 8.2, the Pi bench's 10.0) or the host GIC is a GICv2.
- The aarch64 clock is a Kconfig choice (`WASMOS_RTC_*`, "Real-time clock
  (aarch64)"); both serve the `rtc` protocol through the shared core
  (`src/drivers/rtc/core/rtc_core.ts`), as the x86_64 CMOS driver now does. The
  default `pl031` drives QEMU virt's PL031, which acpi-bus publishes from a
  board table (the DSDT omits it; keyed on QEMU's OEM ID plus a GTDT).
  `rtc_efi` uses UEFI GetTime/SetTime: the loader calls SetVirtualAddressMap
  with every runtime region at its kernel direct-map address and hands the
  table over in `boot_info` (version 7), and the kernel calls it for the
  `rtc_efi_get`/`rtc_efi_set` host calls under the `rtc.efi` capability. CI
  builds the PL031 choice only.
- The display on aarch64 is a virtio GPU (`qemu_display` in `ARCHES`;
  `QemuConfig.display_devices` replaces it per session, ramfb for the
  mode-setting tests), and x86_64 drives one in place of bochs
  (`-vga none -device virtio-gpu-pci`). edk2's GOP for it is blit-only, so the
  loader allocates a zeroed BGRX scanout as
  `EFI_LOADER_DATA` and hands it over as the framebuffer. Two drivers bind the
  function (`1AF4:1050`): the generic native `framebuffer` driver serves the
  text console on it, and `virtio_gpu` (WASM) creates a 2D resource backed by
  the scanout's pages, sets scanout 0, and presents damage that the compositor
  and the FBTEXT server report through `DISPLAY_IPC_FLUSH_REQ` (client-owned
  rect descriptors), plus a full present on every idle 250 ms loop tick for
  the kernel's own writes. The FBTEXT server learns its presenter from
  `FBTEXT_IPC_PRESENTER_REQ`. Runtime modes on it go through the presenter:
  the FBTEXT server sends `DISPLAY_IPC_SET_MODE_REQ` and `virtio_gpu` re-points
  scanout 0 at a resource of the new geometry over the same pages, which the
  loader sizes for the largest listed mode (1600x900). A framebuffer backend may decline a framebuffer
  that is not its adapter's (`FBTEXT_BACKEND_DECLINED`; ramfb without
  `etc/ramfb`), and device-manager retires a device whose driver exits 0
  before READY instead of retrying it. The PCI and ACPI rule tables hold 32
  rules each and report rules that do not fit.
- Keyboard and mouse on aarch64 are virtio-input (`src/drivers/input/virtio_input/`):
  QEMU virt carries `virtio-keyboard-pci` and `virtio-mouse-pci` at slots 0x1c
  and 0x1d (`qemu_input` in `ARCHES`), and device-manager spawns one instance
  per function (modern id 0x1052), supervised. An instance registers `kbd` when
  its device reports keys and no axes, translating evdev codes to PS/2 Set 1
  scancodes, or `mouse` when it reports relative axes, splitting each report
  into 8-bit steps; the vt and compositor see the PS/2 protocols unchanged. A
  device with absolute axes only (QEMU `virtio-multitouch-pci`) is declined:
  the driver resets it and exits 0 (#576); QEMU's tablet reports a relative
  wheel too and is taken for a mouse (#580). Bring-up is asynchronous throughout:
  pci-bus through a service watch, MSI-X query and bind as loop intents (INTx
  fallback), registration and READY as intents. `tests/test_virtio_input.py`
  types through QMP into tty1's CLI.
- Native driver ABI 17: `xfer_buffer_borrowed_size(borrow_id)` reports how
  large a buffer a native service mapped from a borrow is. The compositor
  refuses a lent surface smaller than its window's stride x height at attach
  (`GFX.INVALID`) and reads window titles only as far as the client lent, so
  no client can make a composite read past a mapping (#481); compositing
  bounds rows and columns by the surface (#479).
- Native driver ABI 16: native drivers reach memory-mapped register windows
  (`io_region_read`/`io_region_write`, through `io_region.c`), allocate
  driver-owned DMA regions (`dma_region_alloc`; all three region allocators
  share `dma_region_reserve` in `hostcall_dma.c`), and a framebuffer driver
  reports a runtime mode change with `framebuffer_set_geometry`, so the
  kernel's framebuffer info -- what the compositor remaps from -- follows it.
  The framebuffer drivers share one FBTEXT server
  (`src/drivers/gpu/framebuffer/fbtext_server.c`). An ACPI rule's driver gets the
  DMA its manifest declares (`dm_acpi_caps`).
- Interrupt grants are lists of interrupt identifiers -- an ISA line on
  x86_64, a GIC SPI INTID on aarch64 -- carried in the spawn descriptor
  (`wasmos_spawn_caps_v2_t`: `irq_count` + `uint32_t irqs[]`, at most
  `WASMOS_IRQ_GRANT_LIMIT`), stored in the capability profile and checked by
  `capability_irq_line_allowed`; an interrupt needs `DEVMGR_CAP_IRQ`. The
  packed spawn opcodes that carried a 16-bit IRQ mask and one I/O window in
  argument words (`SPAWN_CAPS`, `SPAWN_PATH_CAPS`, `SPAWN_CAPS_SYNC`,
  `SPAWN_PATH_CAPS_SYNC`) are retired: every grant travels in a descriptor
  (`SPAWN_CAPS_V2`, ready-gated with a timeout, for pci-bus and acpi-bus;
  `SPAWN_WATCHED` for rule drivers), and a path spawn with arguments and no
  grant is `SPAWN_PATH_SYNC` with `args_len`.
- Supported build/test hosts: x86_64-linux, aarch64-linux, aarch64-darwin
  (`hosts` in `tests/batteries.json`). CI runs the kernel unit tests on both
  Linux hosts (aarch64-darwin is tested locally; macOS runners are scarce)
  and builds and bring-up boots the aarch64 tree on aarch64-linux; QEMU batteries run on
  x86_64-linux (KVM) and aarch64-linux (TCG on GitHub's arm64 runners). Each
  runtime's tree is built once per CI run (`prebuilt-tree`) and every battery
  job runs from it through `scripts/ci_battery_handoff.py`, installing only
  QEMU and its firmware (and LLVM for language-runtimes, whose SDK tests
  compile); on such a tree (`WASMOS_TEST_PREBUILT=1`) a test whose build
  output is missing fails instead of skipping (`requires_build_output`,
  `skip_unless_built`). `test_ring3_smoke_target` builds a shadow tree and runs
  in the `defconfig` job instead. A cell `self_hosted` lists in
  `tests/batteries.json` runs under KVM on the self-hosted Raspberry Pi 4
  runners as a GICv2 guest (`WASMOS_QEMU_GIC_VERSION=2`, Debian's AAVMF,
  timeout scale 2), except for a fork's pull request; the list is empty until
  those runners serve KVM (#747). Under KVM on a Pi the six longest aarch64
  cells pass and take 8-19 minutes each. The harness accelerates a host-native
  guest (KVM, or HVF for aarch64 on macOS) and runs a foreign one under TCG.
- Kconfig's top-level menus follow the system: Target, Kernel (with the boot
  command line, which generates `\kernel.cmdline`), Drivers (the RTC choice and
  a switch per optional driver, which drops its build, its boot rules and its
  ESP package), User interface (keyboard layouts, preferred display mode, font
  weights), Package signing, Applications (languages, demo apps, Games),
  Networking (static or DHCP eth0, which generates `/boot/system/net/interfaces`),
  Emulation (RAM, CPU count, the interactive targets' NIC backend -- user NAT,
  vmnet or a Linux bridge -- and on a macOS host QEMU's full keyboard grab) and
  Debugging and testing (tracing, probes, the boot self-tests). Tests whose
  subject an option removes skip through `requires_option` / `requires_package`.
  An optional driver, service, utility or example carries its switch beside it: a
  `Kconfig` in its directory and `CONFIG` in its `BUILD.py`; switched off, its
  packages leave the ESP, the boot rules that run them are dropped, and the
  integration tests that need them skip.
- Developer checks: `fmt`, `fmt-check`, `lint`, and `quality` are Ninja targets
  (root `BUILD.py`) backed by `scripts/quality.sh`; only first-party source roots
  are in scope.
- Build: `./configure <dir> <defconfig>` seeds `<dir>/.config` once and
  generates `<dir>/build.ninja` from Kconfig plus per-directory `BUILD.py`
  manifests (`scripts/buildgen/`); build.ninja regenerates itself when `.config`,
  a Kconfig file, a manifest, a globbed directory or the generator changes. It
  builds the kernel, the loader, all guest and native modules,
  WARP AOT payloads, initfs, the ESP, the WFS/GPT fixtures, the host tools and
  the SDK, with per-object compiles and compiler depfiles; writes
  `compile_commands.json`; and defines every run, test and quality target
  (`docs/BUILD_SYSTEM.md`). A `ccache` on `PATH` launches the C/C++ compile
  edges (`--no-ccache` turns it off), with one cache per checkout in
  `.cache/ccache` shared by its build directories and worktrees; CI restores
  that directory per job. The build directory defaults to `out/default`;
  configure links `<srcdir>/compile_commands.json` to the first configured
  directory (`--ide-link` re-points, `--no-ide-link` skips; the ring-3 shadow
  trees skip), and `.run/` carries shared CLion run configurations against
  `out/default`. Measured against the previous CMake build on
  2026-11-21: stripped kernels, every non-Rust/Go `.wap`
  including all 50 AOT payloads, initfs and the disk images byte-identical;
  ESP trees identical (the Ninja ESP additionally stages
  `system/drivers/virtio_serial.wap`, which the device-manager rules load and
  the CMake build never staged); `lint` covers a superset of the files the
  CMake index covered.
- **Bochs** runs as `run-bochs` (COM1 on the terminal), `run-bochs-ui` (SDL2
  display) and `run-bochs-test` (boot to the CLI prompt) on x86_64 trees, through
  `scripts/run_bochs.sh`. Bochs is not vendored: the script fetches the commit
  Kconfig pins (`WASMOS_BOCHS_COMMIT`, upstream `6433960d02be`) into
  `.cache/bochs` and builds it there per commit and CPU count. The ESP boots
  from an MBR-partitioned FAT16 image, because `/boot` is matched against the
  firmware's boot partition and a whole-disk FAT reports none. fs_fat reads the NT case bits
  (byte 12: 0x08 base, 0x10 extension lowercase, #471), so the host-written
  image's `system/keys/*.pem` list as written instead of `*.PEM`, which is
  what the keyring's case-sensitive match needs; `run-bochs-test` has not
  been rerun since. fs_fat does not set the bits on names it creates (#498).
  COM1 input reaches the CLI (acpi-bus evaluates Bochs' DSDT with uACPI, so the
  serial driver starts). Interactive sessions end with Ctrl-]. The macOS virgl QEMU
  `fetch-qemu-gl` downloads is pinned in Kconfig the same way
  (`WASMOS_QEMU_GL_RELEASE`, `WASMOS_QEMU_GL_SHA256`).

## Boot and Kernel

- Boot handoff is stable: `BOOTX64.EFI` loads `kernel.elf` and `initfs.img`,
  exits boot services, then enters `_start` and `kmain(boot_info_t *)`.
  Executable kernel segments are allocated as EfiLoaderCode and the rest as
  EfiLoaderData (`src/boot/efi_elf_load.h`, host-tested in
  `test_efi_elf_load`). Firmware that maps EfiLoaderData execute-never
  (edk2 2025.02, Debian trixie AAVMF) therefore boots under TCG. CI's
  `aarch64_warp_smp` defconfig job boots that firmware as well. Under HVF that
  firmware hangs inside ExitBootServices: its GIC driver takes the GICv2 path
  with a CPU-interface base of 0 and polls GICC_IAR forever. That is a firmware
  and HVF interaction, outside the loader.
- The kernel provides paging, preemptive thread scheduling, process lifecycle,
  IPC, capabilities, transfer buffers, shared memory, DMA policy, and panic
  diagnostics. Fatal exception reports retain the fault-time frame chain and
  resolve in-kernel symbols; `scripts/decode_kernel_panic.py` adds host-side
  file/line resolution.
- Scheduling is thread-centric. Ring-3 thread creation/join/detach/yield/exit
  and cooperative user-space reentrant mutexes are implemented. SMP has AP
  bring-up, per-CPU state, per-CPU ready queues with work-stealing, and
  hardening for cross-CPU wake/reap/context races. Dispatch takes an exclusive
  READY->RUNNING claim on the thread it is about to resume
  (`cpu_sched_claim_for_dispatch`), which is what keeps two CPUs off one
  `process_context_t` in the window between the pick and `current_thread`.
- Process-manager state and core MM registries use dynamic/list-backed storage
  rather than small fixed process/context/region tables.
- The physical frame allocator's free-extent table is sized at boot for the
  worst-case fragmentation (`pfa_upgrade_ranges`, ~8 bytes per page of RAM), so
  no free and no split is ever dropped; host-tested in `tests/unit/test_physmem.c`.
  A process-manager spawn that cannot get its transfer buffer logs the packed
  `xfer_buffer` reason and the free memory (`[pm] no ... transfer buffer`).
- Every RAM frame is mapped in the physmap at `0xFFFFFF0000000000 + phys`
  (top-level index 510, NX, both architectures; `physmap.h`, #711), so kernel
  stacks, page tables, slab, kmem and runtime allocations take any frame.
  Guests with more RAM than the image window (512 MiB x86_64, 4 GiB aarch64)
  boot: `tests/test_large_ram_boot.py` runs one at 4 GiB (#170). The physmap
  alias of WARP JIT allocations is read/write and not executable, like every
  other (#841). The aarch64 physmap's 4 KiB tables all come from below 4 GiB
  (#712).
- Kernel access to user memory goes through the physmap (#175 phase P1a-0):
  `mm_user_access` checks a `(context, range, access)` against the context's
  regions, demand-maps and pins each page's frame under the page-table lock
  (`paging_pin_user_page_in_root`) and hands a callback one physmap pointer
  per page; `mm_user_read`/`mm_user_write` are `memcpy` over it. No root
  switch, bounce buffer or copy stack remains in `memory.c`. A page mapped
  read-only inside a writable region is refused for a write, and device memory
  is refused (`kernel.USER_PAGE_UNAVAILABLE`). Host-tested against the real
  frame allocator in `tests/unit/test_mm_user_access.c`, including a sibling
  unmap during the access. The ring-0 native loader's `copy_into_root` still
  switches roots (`TODO(#175)` in `native_driver.c`).
- Native images run in ring 3 (#175 phase P1b): a `.wap` v16 header's
  `native_abi` equal to `WASMOS_NATIVE_SYSCALL_ABI_TAG` sends a native package
  through `native_driver_load_ring3` (segments as user regions at
  `MM_USER_IMAGE_BASE`, W^X, a stack with a guard page) and
  `process_enter_user`; the libsys_native start file builds the driver API
  table from the system-call wrappers. Built with `native(..., ring3=True)`.
  The test probe (`/examples/probes/r3probe.wap`, `tests/test_native_ring3.py`),
  font-service (#175 phase P2, `tests/test_font_service_ring3.py`) and
  gfx-compositor (#175 phase P3, `tests/test_gfx_compositor_ring3.py`) and the
  GPU drivers framebuffer, bochs and ramfb (#175 phase P5,
  `tests/test_gpu_drivers_ring3.py`) and net-stack with lwIP and its static
  mbedTLS (#175 phase P4, `tests/test_net_stack_ring3.py`) are built this way;
  only the test probe `examples/r0probe.wap` still runs in ring 0. bochs
  changes modes with `io_region_write` on its manifest's region 0, widened to
  `0x01CE`-`0x01D0` so the 16-bit data access at `0x01CF` lies inside it.
  `/sys/proc/<pid>/ring` reports a process's level (#669). The loader accepts
  lld's RELRO layout, a range that starts inside a page together with its
  segment (#818).
- Font IPC round trips, ring 0 vs ring 3 (#175 P2, 2026-12-24,
  `font_probe bench <n>`: one request in flight, timed with sched_ticks, WARP
  SMP, 4 vCPUs). aarch64 under HVF, n=5000, five runs each: GET_METRICS
  ~151 -> ~169 us, MEASURE_GLYPH ~164 -> ~187 us, RASTER_GLYPH_INTO ~297 ->
  ~324 us (+9-14%). x86_64 under TCG, n=1000: ~1.64 ms, ~1.65 ms and
  ~3.4-3.8 ms either way, within run-to-run variation.
- The framebuffer is gated on `mmio.map` from both loaders (#762): the ring-0
  table's `xfer_buffer_acquire` and `console_register_fb` call the system
  calls' bodies, and its `framebuffer_info`, `framebuffer_pixel` and
  `framebuffer_set_geometry` ask the same `mmio.map` check
  (`sys_native_framebuffer_allowed`). So the geometry, the pixel and mode
  calls, a `BUFFER_KIND_FRAMEBUFFER` object and the framebuffer controller
  role need `mmio.map`, and the controller role also an endpoint and a mapped
  framebuffer object of the caller's own. The ring-0 table's refusals stay
  NULL / -1 where its ABI says so (TODO(#583)). gfx-compositor and the
  framebuffer and bochs drivers declare `mmio.map`
  (`tests/test_framebuffer_gate.py`, with `/examples/probes/r0probe.wap`, the probe
  built for the ring-0 loader with only its `fb-gate` and `hold` modes).
- Full-screen composite, ring 0 vs ring 3 (#175 P3, 2026-12-24): a temporary
  build of gfx_compositor composes the 1280x800 scene 200 times when it first
  takes the screen and times the loop with sched_ticks (4 ms ticks); one
  sample per boot, ring-0 and ring-3 boots interleaved, WARP SMP, 4 vCPUs,
  headless graphical session with gfx_smoke, on a host other QEMU sessions
  loaded. aarch64 under HVF, ten boots each: the samples fall in two groups by
  what the scene holds when the loop runs, ~260-280 us (ring 0, 4 boots) vs
  ~280-400 us (ring 3, 7 boots; 13-20 ticks, so one tick is ~7%) and
  ~1.96-2.2 ms (ring 0, 6 boots) vs ~1.68 ms (ring 3, 3 boots). x86_64 under
  TCG, three pairs: 22.3, 24.2, 31.1 ms (ring 0) vs 25.5, 27.0, 33.5 ms
  (ring 3), +8-15% within each pair. The loop makes no system call; the x86
  TCG difference is not explained yet.
- net-stack, ring 0 vs ring 3 (#175 P4, 2027-01-01): the same tree with
  only net-stack's package differing, ring-0 and ring-3 boots interleaved,
  WARP SMP, 4 vCPUs, host timing from the command to its output line. A
  16 MiB HTTP body fetched by `curl -o /dev/null` from the SLIRP gateway, a
  verified HTTPS fetch and `net_tcp_echo`. Raspberry Pi 4 under KVM (GICv2,
  four boots each, five runs per boot): medians 34.6 s (ring 0) and 34.9 s
  (ring 3) for 16 MiB (0.48 MB/s), HTTPS ~0.20 s and echo ~0.17 s either
  way. aarch64 under
  HVF on an Apple Silicon host loaded by other sessions: medians 12.9 / 18.2 s
  (ring 0) vs 16.8 / 15.1 s (ring 3) in two rounds, HTTPS and echo ~0.12 s
  either way. aarch64 under TCG (2 MiB, three pairs): medians 7.1 s vs 8.7 s,
  HTTPS and echo alike. QEMU `-d int` under TCG counts the system calls
  net-stack makes at ring 3: ~26k while the system boots, ~55k for the 2 MiB
  body (~27 per KiB), ~3.5k for the HTTPS fetch, and ~1,430/s while idle,
  when it wakes every ~12 ms (its RX poll cadence) for ~17 calls. `getpid`
  is 38% of them: the ring-3 table's `sched_current_pid` is a system call,
  and its result only fills the context-id arguments the kernel ignores
  (docs/architecture/11, "Native System Calls"); then `ipc_recv` 22%,
  `sched_ticks` 16-19% (`sys_now`), `ipc_notification_take` 10-12%.
- Boot cost baseline for the #175 migration, measured 2026-12-23 at
  `3b3334bfe6` (kernel's first line to the CLI prompt, `-smp 4`, 512 MiB, the
  `run-qemu-test` session; exceptions from `-d int`): aarch64 WARP under TCG
  makes 290k-336k SVCs per boot to halt (the 827k/452k figures above predate
  the later receive-path work) and takes 245-265 s on a Pi 4 and about 58 s on
  an Apple Silicon host; x86_64 WARP on KVM takes 5.4-5.8 s. The
  user-memory accessor changed none of these beyond run-to-run variation.
- Ring-3 FP/SIMD state survives preemption on both architectures (#769, doc
  08, "FP/SIMD state"): the preemption path copies the trap frame's FP area
  into `ctx.fp_state` and the context switch loads it before resuming user
  mode. x86_64's timer stub saves a ring-3 thread's x87/SSE state into its
  context on entry; aarch64's vectors already saved q0-q31/FPSR/FPCR.
  `tests/test_fp_preempt.py` runs three f64-heavy WARP guests on one CPU.
  The other x86_64 entries do not preserve XMM0-XMM15 (`int 0x80` is
  caller-saved, and the native wrappers declare them clobbered). Restoring
  the state at those exits wedges the SMP boot in a TLB-shootdown wait with
  every CPU NMI-blocked (#796).
- Cross-CPU TLB invalidation: `paging_invalidate_range_all` returns once every
  CPU has dropped the range -- an NMI request/acknowledgement on x86_64
  (`tlb_shootdown.c`, host-tested in `test_tlb_shootdown`), broadcast
  `TLBI ...IS` on aarch64. Linear-memory decommit frees a frame only after its
  page is invalidated everywhere (`test_linmem_slots`), and device windows are
  reference-counted and unmapped when their last driver is reaped
  (`test_device_window`, `test_capability`). aarch64 roots carry ASIDs, so a
  root switch flushes nothing. `tests/test_tlb_shootdown.py` checks both from
  a booted kernel (`debug.tlb_shootdown_test=1`, `debug.asid_test=1`).

## Runtime, Isolation, and IPC

- No guest code runs in ring 0 (#841, docs 06, 11, 31 and 41).
  A module's wasm start function runs in ring 3, as the first ring-3 call into
  the module: a single module's before its entry export, a spawned link set's
  in initialisation order before the relocations and constructors, against
  the ring-3 stack fence. A trap in it ends the process with
  `app_entry.START_FUNCTION` (a link set's with `dl.INSTANTIATE`). The start
  function of a library `dlopen` links is called by libc's `dlopen`, before
  the library's relocations and constructors, through the table slot
  `dl_load` answers in `wasmos_dl_load_t.start` (request version 2; WARP
  records the start function's body offset, binary revision 5, a sanctioned
  patch); a trap in it ends the calling process with `app_entry.TRAPPED`. A
  CPU exception in any start function (x86_64's `#DE` for a division by
  zero, which WARP's x86_64 code leaves to the CPU) ends the process through
  the user-exception handler with -11. The kernel's physmap alias of JIT code
  is not executable. `tests/test_start_function.py`
  (examples/c/startfn_probe, start sections set by
  `scripts/wasm_set_start.py`) covers `unreachable`, division by zero and
  unbounded recursion in the start function of a module, a link set and a
  `dlopen`ed library, and start functions that return before the entry or
  the constructors, from JIT and AOT code.
- The wasm service runtime of `src/libsys/wasm` (coroutines, IPC futures, the
  service runtime, service-class watches, the sysfs owner helper) is part of
  libc (#810, docs 14 and 41): it builds into `libc.a` and `libc.wlp`, and
  `libsys.a` and `libsys.wlp` are not built. `libc.wlp` needs no library and
  imports no `env` function, so libc's file layer, which runs on the
  runtime's event loop and FS request futures (#808), loads in any link set
  holding `libc.wlp`; `examples/c/libc_files`, whose link set is itself and
  `libc.wlp`, reads a file (`tests/test_dylink_probe.py`, Regression: #810).
  The package reader (`wasmos/wap_meta.h`) builds into `libcbor.a` and
  `libcbor.wlp`. `wasmos-clang`, `-rustc`, `-zig` and `-tinygo` key libc and
  the runtime on `libc.wlp` in a manifest's `[libraries] needed`, which counts as named when a named system
  library needs it (`scripts/sdk_needed.py`), so a link set never holds
  `libc.a` members beside `libc.wlp`; `wasmos-clang`, `wasmos-zig` and
  `wasmos-rustc` refuse a runtime source handed to a module that loads
  `libc.wlp`. `wasmos-zig` compiles a module's C files to objects ahead of its
  `-l<name>` archives.
- CBOR and vector images are system libraries (#698, doc 41):
  `libcbor.wlp` (`wasmos/libcbor.h`, a handle-based reader and writer over
  TinyCBOR, error domain `cbor`) and `libvg.wlp` (`wasmos/libvg.h`, SVG and
  TinyVG parsing and RGBA rasterizing, error domain `vg`), bound for C, Zig,
  Rust, Go and AssemblyScript. `libsys.wlp` needs `libcbor.wlp`; libui's
  vector icons draw through libvg; static programs link
  `libcbor.a` and `libvg.a`. Each `dylink_*` example round-trips a CBOR map
  and rasterizes an SVG (`tests/test_dylink_probe.py`);
  `tests/unit/test_libcbor.c` and `test_libvg.c` cover the header contracts.
- 2D vector graphics are a system library written in Rust (#1244, doc 41
  "Libraries Written in Rust"): `libvector.wlp` (`src/libvector`,
  `wasmos/libvector.h`, error domain `vector`, id 57) is `vello_cpu` 0.5.0
  (unpatched, from crates.io) behind a flat C API of canvases (paths, solid
  and linear-gradient paint, strokes, fill rules, transforms) and fonts
  (TrueType from memory, glyph runs without shaping), every argument checked
  before `vello_cpu` sees it, magnitudes included (2^24-pixel geometry,
  2 GiB of canvas pixels), since a panic ends the process. `cargo_wasm_module`
  builds it with Rust 1.94.0 (`RUST_LIBRARY_TOOLCHAIN`, `RUSTC_BOOTSTRAP=1`
  for `-Zbuild-std` and `-Zdefault-visibility`) offline from a vendor set in
  `.cache/cargo-vendor`, named by its key; it imports only the link set and
  `libc.wlp`'s allocator (`wasmos-libc-alloc`, `src/shared/rust/libc_alloc`).
  1.2 MB of wasm, 5.2 MB packed with its aarch64 AOT binary. Behind
  `WASMOS_LIB_VECTOR` (default y, needs `RUST_ENABLE`); staged for C only
  (#1301). It renders at `fearless_simd`'s scalar level: the 256x256 scene of
  `examples/c/libvector_probe` matches a host build of the crate byte for byte
  and takes 1.2-1.3 ms per frame on aarch64 HVF; the 640x400 Vello playground
  scene of `examples/c/vello_anim` (text included) about 4 ms, and
  `ui_canvas_blit` copies it into a libui window in 0.5-0.6 ms (62 fps paced,
  130-165 fps unpaced). `tests/test_libvector.py` (29 API checks, oracle, import
  set, AOT), `tests/test_rust_wlp.py` (`librustwlp.wlp`: constructor, statics,
  function pointers both ways, 16- and 64-byte-aligned boxes, `core::fmt`) and
  `tests/test_vello_anim.py` (oracle frames, on-screen pixels);
  `tests/test_cargo_vendor.py` and `tests/test_cargo_quality.py` cover the
  vendor sets and the Cargo crates' gates. A tree without the pinned
  toolchain fails the build of each Rust library, `run-kernel-unit-tests` and
  `lint` naming what is missing, unless configured `--set RUST_ENABLE=n`; the
  tests skip only when the switches are off. libvg (#1302) and
  libui (#1303) do not draw through it yet.
- Deflate, zlib and gzip are a system library (#826, doc 41): `libz.wlp` is
  zlib-ng 2.3.3 (`libs/zlib-ng`, unmodified) in zlib-compat mode with
  architecture optimizations off (`scripts/buildgen/zlib_sources.py`), behind
  the flat API of `wasmos/libz.h` (one-shot calls, bound, CRC-32 and
  Adler-32, compressing and decompressing streams, gzip files of several
  members; error domain `zlib`, id 50) and zlib's own `zlib.h` API, which it
  exports unchanged. Bound for C,
  Zig, Rust, Go and AssemblyScript; static programs link `libz.a`. The
  Kconfig "Libraries" menu holds its switch, `WASMOS_LIB_ZLIB` (default y):
  off, the library, its SDK headers and bindings and its probes are neither
  built nor installed (scripts/sdk_stage.py restages the sysroot's headers
  and bindings whole). `tests/test_libz.py` runs `examples/c/libz_probe` (C,
  `-lz`, including `compress2`/`uncompress`, three runs and AOT) and the
  `libz_*` probe of every other language; `tests/unit/test_libz.c` (also
  under ASan/UBSan) covers round trips in every format and level, reference
  zlib streams, every truncation, corrupt check values, a preset dictionary,
  trailing bytes, short buffers and refused arguments. Not built: the gzFile
  functions (`gzopen`, `gzread`, ...), whose layer reports through `errno`
  (#1167).
- Zstandard is a system library (#825, doc 41): `libzstd.wlp` is zstd 1.6.0
  (`libs/zstd`, unmodified) with no assembly, threads, legacy decoders or
  dictionary builder (`scripts/buildgen/zstd_sources.py`), behind the flat
  API of `wasmos/libzstd.h` (one-shot calls over one or more frames, bound,
  first-frame content size and length, compressing and decompressing
  streams; error domain `zstd`, id 51; one-shot decompression writes into
  the caller's buffer with no window allocation, a decompressing stream
  accepts windows up to 2^27 bytes unless `wasmos_zstd_set_window_max` sets
  another cap) and zstd's own `zstd.h` and `zstd_errors.h` API, which it
  exports unchanged (no `zdict.h`); zstd's internals stay hidden. Bound for C, Zig, Rust, Go and AssemblyScript;
  static programs link `libzstd.a`. Its switch is `WASMOS_LIB_ZSTD` in the
  "Libraries" menu (default y). `tests/test_libzstd.py` runs
  `examples/c/libzstd_probe` (C, `-lzstd`, including `ZSTD_compress` /
  `ZSTD_decompress`, three runs and AOT) and the `libzstd_*` probe of every
  other language; `tests/unit/test_libzstd.c` (also under ASan/UBSan) covers
  round trips at negative to strong levels, frames of the reference zstd,
  concatenated and skippable frames, every truncation, corrupt checksums,
  headers and blocks, a dictionary ID, an oversized window, the allocation
  size of a wide-window frame decoded into a small buffer, a stream's window
  cap, short buffers, refused arguments and flushed streams.
- bzip2 is a system library (#1164, doc 41): `libbz2.wlp` is libbzip2 1.0.8
  (`libs/bzip2`, sourceware.org's `bzip2.git` at tag `bzip2-1.0.8`,
  unmodified) built from its library sources with `BZ_NO_STDIO`
  (`scripts/buildgen/bzip2_sources.py`), behind the flat API of
  `wasmos/libbz2.h` (one-shot calls over one or more concatenated streams,
  bound, compressing and decompressing streams, the small-memory decoder;
  error domain `bzip2`, id 52; a decoder allocates what a stream's header
  asks for, at most 3.6 MB plus about 64 KiB of tables, and
  `wasmos_bz2_set_block_max` refuses a larger block before allocating it)
  and libbzip2's own `bzlib.h` API, which it exports by name; libbzip2's
  internals stay hidden. Bound for C, Zig, Rust, Go and AssemblyScript;
  static programs link `libbz2.a`. Its switch is `WASMOS_LIB_BZIP2` in the
  "Libraries" menu (default y). `tests/test_libbz2.py` runs
  `examples/c/libbz2_probe` (C, `-lbz2`, including
  `BZ2_bzBuffToBuffCompress` / `BZ2_bzBuffToBuffDecompress`, three runs and
  AOT) and the `libbz2_*` probe of every other language;
  `tests/unit/test_libbz2.c` (also under ASan/UBSan) covers round trips at
  every level, the reference bzip2's stream byte for byte, concatenated
  streams with cuts, junk and bad headers after the first, every truncation,
  corrupt signatures, blocks and CRCs, every bit flip, short buffers, refused
  arguments, the flush and finish sequencing of compressing streams, and the
  decoder's largest allocation (exact at level 9, small mode, and under a
  block cap at every step size). Not built: bzlib's BZFILE functions
  (`BZ2_bzopen`, `BZ2_bzRead`, ...), since `BZ2_bzdopen` needs `fdopen`
  (#1174).
- LZMA/XZ is a system library (#1165, doc 41): `liblzma.wlp` is xz-utils'
  liblzma 5.8.5 (`libs/xz`, a subtree of `github.com/tukaani-project/xz` at
  the signed tag `v5.8.5`, tag object `80e7533bc9`, commit `4ff438ec45`,
  unmodified) compiled from an explicit source list with hand-written
  defines (`scripts/buildgen/xz_sources.py`): no autotools or CMake run and
  nothing under `tests/` is in a build edge (CVE-2024-3094); no threads (the
  `_mt` coders are not built), no assembly or CLMUL/ARM64 CRC; checks CRC32,
  CRC64, SHA-256; filters LZMA1, LZMA2, delta and the BCJ filters, encoders
  and decoders; the .lzma, MicroLZMA and lzip formats. It sits behind the
  flat API of `wasmos/liblzma.h` (.xz one-shot calls over one or more
  streams with stream padding, bound, compressing and decompressing streams;
  error domain `lzma`, id 53; a decoder decodes within a memory limit,
  `WASMOS_LZMA_MEMLIMIT_DEFAULT` = 128 MiB or the caller's, and refuses a
  stream that needs more before allocating its dictionary) and liblzma's own
  `lzma.h` API with its `lzma/` subheaders, which it exports; liblzma's
  internals stay hidden. Bound for C, Zig, Rust, Go and AssemblyScript;
  static programs link `liblzma.a`. Its switch is `WASMOS_LIB_LZMA` in the
  "Libraries" menu (default y). libc gained `memchr` for liblzma's filter
  string parser. `tests/test_liblzma.py` runs `examples/c/liblzma_probe` (C,
  `-llzma`, including `lzma_alone_*`, three runs and AOT) and the
  `liblzma_*` probe of every other language; `tests/unit/test_liblzma.c`
  (also under ASan/UBSan) covers round trips at several presets with every
  check, the xz CLI's streams (single- and multi-threaded) and its
  single-threaded bytes byte for byte, `lzma_alone_*` and raw LZMA1, two
  streams with and without padding, every cut inside the second, junk and
  bad padding after the first, every truncation, a bad magic, check value,
  check type and filter ID, every bit flip, short buffers, refused
  arguments, the flush and finish sequencing of compressing streams, and the
  decoder's largest allocation under its memory limit (a header asking for a
  1.5 GiB dictionary at every step size, and the second stream of a
  sequence).
- One compression API and zip archives are a system library (#1166, doc 41):
  `libcompress.wlp` (`src/libcompress`, `wasmos/libcompress.h`; error domain
  `compress`, id 55) puts deflate, zlib, gzip, zstd, bzip2, .xz and .lzma
  behind one flat handle API -- one-shot calls, streams with
  RUN/FLUSH/FINISH steps, AUTO detection by magic, `wasmos_compress_detect`,
  and the `wasmos_compress_methods` mask -- and reads and writes zip archives
  (ZIP64 included) over minizip-ng 4.2.2 (`libs/minizip-ng`, a subtree of
  `github.com/zlib-ng/minizip-ng` at tag `4.2.2`, commit `7b2387161c`,
  unmodified; `scripts/buildgen/minizip_sources.py`: `mz_zip.c`,
  `mz_strm.c`, `mz_strm_mem.c` and `mz_crypt.c`, no CMake run, no
  encryption, PPMd, OpenSSL, iconv or compat layer). minizip-ng's codec
  streams (`mz_strm_zlib.c`, `_bzip.c`, `_lzma.c`, `_zstd.c`) are not
  compiled: `src/libcompress/zip_codec.c` defines the
  `mz_stream_<codec>_create` functions `mz_zip.c` calls over libcompress's
  own streams, so a zip entry decodes through the same decoder and under the
  same memory limit as a stream (`WASMOS_COMPRESS_LIMIT_DEFAULT` = 128 MiB:
  the zstd window, the xz and LZMA memory limit, the bzip2 block size), and
  an archive opened from or written to a path goes through stdio
  (`src/libcompress/zip.c`). The zip reader refuses encrypted entries, stops
  an entry at the first byte past its declared size (OVERSIZE), checks the
  end of its data against the declared size and CRC-32, bounds every read by
  the caller's buffer, and extraction refuses absolute names, `..`
  components, backslashes, drive prefixes and paths through a symbolic link
  (UNSAFE_NAME). The methods follow the codec libraries' switches:
  `WASMOS_LIB_COMPRESS` (default y, `depends on WASMOS_LIB_ZLIB`) and each
  of `WASMOS_LIB_ZSTD`, `_BZIP2`, `_LZMA` turns its method on and adds its
  library to `libcompress.wlp`'s NEEDED; a method a build lacks is
  `UNSUPPORTED_METHOD`. libc gained `<time.h>` (`time_t`, `struct tm`,
  `timegm`, `mktime`, `gmtime_r`, `localtime_r`, with UTC as local time) for
  `mz_zip.c`'s DOS dates. `tests/test_libcompress.py` runs
  `examples/c/libcompress_probe` (C, `-lcompress`, two runs and AOT; an
  archive extracted to and written under `/tmp`) and the `libcompress_*`
  probe of every other language; `tests/unit/test_libcompress.c` (also under
  ASan/UBSan, and built without zstd, bzip2 and xz) covers round trips of
  every method one shot and in small steps, every magic and its prefixes,
  every truncation, corrupt and trailing input, the memory limit through a
  recording allocator (hostile zstd windows, xz and LZMA dictionaries, a
  bzip2 block, in a stream and inside a zip), zip archives of mixed methods,
  70 000 entries and hand-made ZIP64 records, encrypted and unsupported
  entries, every truncation and miscounted central directory, CRC and size
  mismatches, bombs in every method, zip slip through every name form and a
  symbolic link, and path archives. Not done: path archives of 2 GiB and
  more, and archives written in place rather than assembled in memory
  (#1186); modification times and permissions on extraction (#1187). `ln`
  and `mkdir` start with 128 KiB of memory, since `wasmos_strerror` links
  every domain's descriptions (#1188).
- A running WARP program loads libraries with `dlopen` (#713, doc 41,
  "dlopen"): the `dl_load` and `dl_sym` host calls append a member to the
  running link set, and libc's `dlfcn.h` reads the package, answers the
  kernel's NEED_LIBRARY / NEED_MEMORY requests, and runs the library's
  relocations and constructors. `tests/test_dlopen_probe.py`
  (examples/c/dlopen_probe) covers a library and the library it needs, the
  failure codes, ten load-and-exit cycles and AOT. Not tested: a failure after
  the library's instance exists, which a C-built library cannot reach (it
  needs a trapping start section or a full table).
- A library's functions may be native code (doc 41, "Native-Backed
  Libraries"): a `.wlp` of package format 15 carries a native payload per
  architecture next to its wasm facade, the kernel maps the payload and its
  fiber stacks into the process and binds the facade's `wasmos:native`
  imports to it, and native code reaches wasm code only by suspending its
  fiber in a callback. `scripts/gen_native_lib.py` generates both halves of
  the bridge from a `*.nlib.yaml` (C facade). `tests/test_native_backed_probe.py`
  (examples/c/native_probe) covers calls, callbacks, re-entry, fiber
  exhaustion, the native stack and heap, AOT and load-time compilation,
  `dlopen`, and a trap and a stack overflow ending only the process, on
  x86_64 and aarch64. Not built: facades in the other languages, and
  payloads for an architecture other than the tree's. Payloads are still
  compiled for the general-purpose registers only.
- A library instance's view of linear memory carries the access of the main
  module's page by page (`linmem_slot_alias`, ring-3 publication from the slot's
  kernel alias), so a read-only transfer-buffer window stays read-only to a
  library's wasm and native code, before and after its view reaches the window
  and across an unmap and re-placement (doc 41, "WARP: One Instance per Module";
  `tests/test_library_ro_window.py`, `test_linmem_slots`; #1054). `dl_load`
  refuses a data block that overlaps a window, read-only or writable, with
  `WASMOS_ERR_DL_BAD_REQUEST`, since it copies the library's data segments in
  through that view (doc 41, "dlopen"), and a position-independent module whose
  data segments do not lie in its own block (an offset other than
  `__memory_base`, or past its MEM_INFO size) with `WASMOS_ERR_DL_DATA_SEGMENT`
  (doc 41, "The Link-Set Profile"; `test_dylink`).
- `libtls.wlp` is mbedTLS 3.6 as a native-backed library (#835, doc 41,
  "Native-Backed Libraries"). Its crypto API (`wasmos/crypto.h`, error domain
  `crypto`) runs through PSA: SHA-2, SHA-3, HMAC of any key length with
  constant-time verification, HKDF, AES-GCM, ChaCha20-Poly1305, X25519 (low-
  order peers refused) and P-256 ECDH, deterministic ECDSA P-256, RSA PKCS#1
  v1.5 and PSS verification (any salt, or the hash-length salt of RFC 8446)
  for 2048- to 4096-bit moduli (`WEAK_KEY` below, `UNSUPPORTED` above), and
  random bytes from WASI `random_get` through a facade callback. Ed25519
  (RFC 8032: key pair, public key of a seed, deterministic signing,
  verification refusing S at or above the group order) comes from
  Monocypher 4.0.3's SHA-512 variant (`libs/monocypher`,
  `src/optional/monocypher-ed25519.c`) in the same payload; signing and
  verification need no entropy. Keys are caller-owned bytes imported per
  call, an Ed25519 call wiping the secret key it expands; mbedTLS allocates
  from the bridge heap. Bound for C (`-ltls`), Rust, Go, Zig and
  AssemblyScript.
  `tests/test_libtls_crypto.py` checks every primitive against published
  vectors or, where none is published (HMAC-SHA3, 8 KiB HMAC keys, HKDF with
  SHA-384 and SHA3-256), independently computed ones (examples/c/libtls_probe),
  plus the refusals of tampered ECDSA, Ed25519, RSA and AEAD inputs, a probe
  in each other language (Ed25519 against RFC 8032 7.1's TEST 3), and the
  fail-closed path on an x86_64 CPU without RDRAND, by the names of the
  checks that answer `NO_ENTROPY`. Where `random_get`
  fails (aarch64 HVF on a CPU without `RNDR`) key generation and private-key
  elliptic-curve operations answer `NO_ENTROPY`, with no fallback generator
  (#649).
  The TLS client (`wasmos/tls.h`, error domain `tls`) speaks TLS 1.2 and 1.3
  as a non-blocking buffer pump: sessions are ids into a payload slot table,
  the caller feeds received ciphertext in and drains ciphertext out, and calls
  answer `WANT_READ`/`WANT_WRITE` instead of blocking. Verification is
  always on (chain to a per-process trust store, the keyring's CA roots
  copied into the process and loaded asynchronously from a keyring holding
  `keyring.register` only, or PEM the
  caller supplies; host name
  required, a DNS name sent as SNI, an IPv4 literal matched against iPAddress
  subjectAltNames with no SNI); certificate dates are not checked
  (`MBEDTLS_HAVE_TIME` off). Without a keyring store the system load answers
  `NO_TRUST` (`test_keyring_ca_roots.py`). `wasmos/tls_net.h` drives a session over a net-stack TCP
  socket's rings, non-blocking (`wasmos_tls_net_pump`) or blocking, in C
  only, and answers `WASMOS_ERR_NET_RESET` after a TCP reset (once what
  arrived before it reached the session), waiting on net-stack's
  `NET_IPC_TX_SPACE_NOTIFY` -- the answer to a wait for room armed in the
  ring header -- while the TX ring is full and while a close drains it; its
  TX doorbell is a ring of net-stack's notification endpoint, which no full
  queue refuses (#1062); the other
  bindings cover the pump and load trust from PEM only (#1045).
  `tests/test_libtls_client_e2e.py` (examples/c/libtls_client) runs host
  servers pinned to TLS 1.3 and to TLS 1.2, in event-loop and blocking form:
  pages by address and by DNS name, a 256 KiB echo checked on both ends with
  close_notify verified by the server, a reset mid-transfer (`NET_RESET`),
  data and close_notify sent just before a reset (still delivered),
  `CERT_UNTRUSTED` for a self-signed chain and `CERT_HOSTNAME` for another
  DNS name or an address the certificate names only as a DNS name or only
  in its common name; under
  aarch64 HVF without `RNDR` the handshake answers `NO_ENTROPY`.
  `tests/unit/test_libtls_tls.c` and `test_libtls_net.c` cover the session
  table, the status mapping and the socket helper's reset, doorbell and
  room waits; `tests/unit/test_ringbuf.c` parks a producer thread on the
  room wait against a consumer thread; `tests/unit/test_libtls_trust.c`
  runs the facade's trust load against stubs and holds
  `wasmos_tls_trust_system_cancel` to returning the keyring's grant, the
  buffer and the load record at every stage.
  `tests/test_libtls_client_e2e.py` also uploads 2 MiB to a server that
  reads nothing for 3 s, which completes only through
  `NET_IPC_TX_SPACE_NOTIFY`. `wasmos_net_tcp_send` waits for room the same
  way and ends with `NET_RESET` on a reset ring (#1050). Not built: client
  certificates, the server
  role, session resumption, TLS 1.3 KeyUpdate (mbedTLS 3.6), ALPN.
  net-stack keeps its static mbedTLS (#175).
- libc has `timingsafe_bcmp` and `timingsafe_memcmp` (`string.h`, best-effort
  constant time: no data-dependent branch in the source or WARP's code), also
  in native services that compile `string.c`; Rust wraps them as
  `wasmos::timingsafe`, AssemblyScript implements them in
  `wasmos.ts` (`timingsafe` namespace); Go and Zig use their standard
  libraries' (`crypto/subtle`, `std.crypto.timing_safe`).
  `tests/unit/test_libc_string.c` covers them.
- A guest receives a whole IPC message in one host call (#671):
  `ipc_recv_messages` / `ipc_try_recv_messages` write up to `len / 32`
  messages into a `wasmos_ipc_message_t` array, and `ipc_last_message` copies
  the last-received one (doc 09, "Whole-message receive"). The runtime writes
  them through `ipc_guest_message.h`; `tests/unit/test_hostcall_ipc.cpp` runs
  every case through it. The C receive paths use them: libc
  (`wasmos_ipc_call_retry`, `wasmos_ipc_message_read_last`, the net and proc
  helpers), libsys (`recv_matching`, `await_reply`, the event loop) and the C
  services and drivers (every C guest; none calls `ipc_select_one`,
  `ipc_drain` or `ipc_last_field`, #767). The libsys receive helpers pass on
  the receive's own code; `WASMOS_ERR_LIBSYS_RECEIVE_FAILED` is retired. The
  Zig (#737), Rust (#748), Go (#757) and AssemblyScript (#758) libraries
  receive whole messages too, and the C and AssemblyScript event loops park
  through `ipc_select_wait_recv` (#728). One aarch64 WARP boot to `boot
  complete` under TCG (`-smp 4`, `-d int`) takes 323k ring-3 system calls
  against 827k before; `ipc_last_field` (382k) and `ipc_drain` (129k) are at
  zero. The largest remaining are `ipc_send` 47k, WARP returns 28k,
  `ipc_try_recv_messages` 27k, `ipc_select_wait` 25k and
  `ipc_select_wait_recv` 20k. The sync exchanges and bare `-1`s left in the
  touched files are #673.
- No libc file call is a synchronous exchange (#673): `open`/`read`/`write`/
  `close`/`stat`/... are requests of libc's synchronous fs client, submitted on
  the fs channel of libc's private loop and waited for by polling that loop,
  parked on its select set; fs-manager's hangup ends the request in flight with
  `WASMOS_PEER_GONE`, after the completions it published before it ended (doc
  14, "libc File Calls"). Every failure of `unistd.c` is a packed code. The
  Rust, Go and Zig synchronous fs calls are requests of the same client; the
  AssemblyScript `File`/`fs` binding is a port of it over the AS channel
  client. Nothing is resent: no fs client of the layer retries on a full
  queue, on `WASMOS_ERR_FS_CLIENT_INFLIGHT` or on `WASMOS_ERR_FS_BUSY` (#817).
  The shell makes no libc file call: its PATH probes and script files are
  filesystem jobs on its own loop (`src/services/cli/cli_file.c`; the script
  runner's `on_load`,
  `on_read` and `on_unload` hooks), each resolving fs-manager's endpoint when
  it starts. Script files are fed to the runner chunk by chunk and a line runs
  once it is whole, so `source /dev/tty` runs each line as it is typed (#817,
  `tests/test_cli.py` `CliTtySourceTests`). Measured on aarch64
  HVF while the shell waits for a script's read of `/dev/tty`: `lsipc` listed
  a third shell endpoint (libc's) with a blocked receiver (`WAIT 1`) before;
  after, the shell has its two endpoints, none blocked, the loop's in its
  select set (`tests/test_cli.py` `CliFileWaitTests`; host cases
  `tests/unit/test_libc_fs.c`, `test_as_fs_request.ts`,
  `test_libc_script_runner.c`). The Go, Zig and Rust `fsRequest` twins and the
  net helpers keep their synchronous exchanges (#139).
- fs-manager takes from the endpoint its select-set wait names, in batches of
  eight, and reads the clock once per turn, so a wake costs one receive and one
  `sched_ticks` (HVF boot: its `ipc_try_recv_messages` calls 60k → 13k). The
  libsys event loop still probes an empty queue once per message it polls with
  a budget of 1, which every async service's runtime does.
- Guests sleep with the `sched_sleep_ms` host call (libc `sleep`/`usleep`):
  the thread waits on its own `sleep_event`, so only its deadline ends the
  sleep, which lasts from `ms` to `ms` plus two ticks (doc 07, "Sleeping"). It
  replaces the select set over an endpoint nothing sends to that acpi-bus's AML
  `Sleep`, Doom's `DG_SleepMs` and the xfer_borrow example used as a timer.
  `tests/unit/test_sched_event.c` V20-V23 drive the real deadline sweep;
  `tests/test_sched_sleep.py` (`sleep_probe`) checks the call.
- Guests and native processes read a monotonic nanosecond clock, the
  `clock_monotonic_ns` host call and system call over the kernel's
  `timer_now_ns()`: the generic timer on aarch64, an invariant TSC calibrated
  against the PIT on x86_64, scheduler ticks on an x86_64 CPU without one
  (doc 07, "Nanosecond Clock"). `tests/unit/test_timer_clock.c` checks the
  scaling; `tests/test_clock_monotonic.py` (`clock_probe`) checks the call.
- The copy trace (`WASMOS_TRACE_MEM`, off by default): libc's `memcpy`,
  `memmove` and `memset` open and close kernel-timed spans with the
  `trace_begin`/`trace_end` host calls, and the kernel logs per-process
  totals per function and log2 size bucket when a process is reaped, net of
  the calibrated host-call cost (doc 25, "Copy Trace").
- Guests' libm is openlibm (`libs/openlibm`, v0.8.8 subtree, #538): libc.a
  carries one object per C99 function in both precisions
  (`src/libc/BUILD.py` OPENLIBM, declared exactly in `src/libc/include/math.h`),
  replacing the hand-written approximations (`sqrtf` of a negative is now NaN,
  as Annex F requires). `powf` is libc's own `src/libc/src/powf.c` over `pow`,
  because openlibm's `e_powf` needs binary128 `long double` on wasm32. `qsort`
  (heapsort, `src/libc/src/qsort.c`), `strtoll` and the C99 classification
  macros are new. Zig modules link these with `-lc` (the Zig driver accepts SDK
  archives); the MIDI service, libaudiocodec and the font service use them and
  no longer carry private math or `qsort`.
- Guests have cross-CPU memory ordering and atomic read-modify-write. WARP
  executes the threads proposal's `atomic.fence`, every `i32`/`i64` atomic load
  and store, and every `atomic.rmw` add/sub/and/or/xor/xchg and `cmpxchg` form
  at 8, 16, 32 and 64 bits, a local, sanctioned patch to `libs/warp` on its
  x86_64 and aarch64 backends (`lock xadd`/`xchg`/`lock cmpxchg`;
  `ldaxr`/`stlxr` loops); TriCore rejects them, and `memory.atomic.wait`/
  `notify` are not decoded. Every atomic is sequentially consistent, and an
  unaligned one traps. C, Zig and Rust-shim guest C is built with atomics, so
  C11 `<stdatomic.h>` works in guests; `wasmos/vring.h` publishes `avail_idx`
  and reads `used_idx` atomically, and `wasmos_ringbuf_set_flags` ORs flags in
  atomically. `tests/test_wasm_atomics.py`, `tests/test_wasm_atomic_rmw.py`
  (including two processes contending on one transfer buffer) and
  `tests/unit/test_warp_atomics.cpp` (every opcode against a reference model,
  and two host threads contending) cover them.
- On aarch64, WARP emits ARMv8.1 LSE atomics (`casal`, `ldaddal`, `ldclral`,
  `ldsetal`, `ldeoral`, `swpal` and their narrow forms) when every CPU has
  FEAT_LSE (`ID_AA64ISAR0_EL1.Atomic`, intersected across CPUs) and
  `WASMOS_WARP_ARM64_LSE` (default `y`) permits it; otherwise the
  `ldaxr`/`stlxr` loops. `.wap` v17 records the CPU features an AOT binary
  requires (`warp_aot --cpu-features`); a binary needing one the system lacks
  runs from its bytecode instead. AOT targets the baseline unless
  `WASMOS_WARP_AOT_ARM64_LSE` is set. `tests/test_warp_lse_aot.py` (an LSE
  AOT package on a Cortex-A72 falls back to the JIT),
  `tests/unit/test_warp_atomics.cpp` (both forms), `test_cpu_features` and
  `test_wasmos_app_aot` cover it.
- Linear memory never relocates: a module that cannot get a
  linear-memory slot is refused with its reason rather than run from a block
  that moves on growth. WARP's reserve hint is per pid. Slot use is queryable
  (`linmem_slots` host call, `sysinfo`), and `linmem.slots=N` on the boot
  command line lowers the limit; `tests/test_linmem_slots.py` runs it out.
- A user-mode context resumes on its thread's kernel entry stack, and a ring-3
  timer preemption runs the scheduler trampoline there too; both used to take a
  stale ring-0 sp or the process stack top, which an NMI could land on above a
  WARP ring-3 call's live frames (`test_process_lifecycle`).
- An ended process's app is torn down at reap (`pm_app_release_pid`), whichever
  way the process ended: apps end through `proc_exit`, which never returns to
  the entry's own teardown, so every app run used to keep its runtime instance
  -- under WARP its module, code, ring-3 address space and that root's
  publication state -- and its copied image (`test_app_churn`,
  `test_process_lifecycle`).
- WARP's allocation tracking table and its root-keyed ring-3 publication
  entries (blocks still in the legacy contiguous layout) are growable lists with
  no capacity; the driver teardown releases a ring-3 root's entry before
  destroying the root, so a reused root frame is published in full. Blocks in a
  dedicated slot publish through a state per slot, cleared when the slot is
  released (`test_warp_mem_tracking`).
- The native and WASM coroutine runtimes share one future/promise core and
  scheduler, `src/shared/coroutines/coroutines_core.c` (#1116 step 1, doc 32
  §49.3): settlement, `then`/`then_flat`, `race`/`all` with one input
  validation, continuation dispatch and cancellation, the ready queue, the run
  loop, start bookkeeping and `join`. It is compiled once per runtime, selected
  by `WASMOS_COROUTINES_RUNTIME_WASM` or `_NATIVE`, over that runtime's records
  (glue headers `coroutines_wasm.h`, `coroutines_native.h`);
  `coroutines_wasm.c` (stackless resume functions) and `coroutines_native.c`
  with `coroutines_<arch>.S` (stackful context switch) supply resume and park.
  The functions crossing the two files are hidden `wasmos_coroutines_*`
  symbols: `libc.wlp` exports none of them, and `libc.a` defines the seven
  of them hidden. Both runtimes have `wasmos_future_then_flat` (native C and
  Zig `futureThenFlat` included); both runtimes pin a task's completion future to its runtime at start, and a
  run loop nested in a coroutine restores the outer runtime when it returns, so
  an await binds to the runtime resuming the caller (#1124; the AssemblyScript
  port follows). Only a `then_flat` success callback's
  `WASMOS_FUTURE_CHAIN_NEXT` adopts the next future; from an error callback it
  rejects the child with `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS` (#1123).
  `libc.wlp`'s exports are unchanged.
- The WARP coroutine switcher, `src/kernel/warp/activation.{h,cpp}` (#204,
  doc 32 §52.3; #1129 #1130 #1131), makes one green-thread activation of a link
  set the running one: per activation it carries every member's
  `__stack_pointer` (the imported `env.__stack_pointer`, or the global a
  fixed-layout main module defines and exports), both native stack fences and
  the trap target of every instance, and each member's shadow-stack bound.
  Entering saves that state as it is outside every activation and leaving puts
  it back, so an export call outside the switcher resumes with its own. No
  kernel code calls it yet (#1156: load coroutine modules as link sets, locate
  every member's `__stack_pointer`); `test_warp_activation` and
  `test_warp_interleave` run it on host WARP, including a fixed-layout main
  module with its library and library members.
- The bound is a sanctioned WARP patch (`libs/SANCTIONED_PATCHES.md`,
  "Shadow-stack bound of a link-set member"): the basedata field
  `Basedata::FromEnd::shadowStackLow` (0 = no bound), checked after every
  `global.set` of a link-set member's `__stack_pointer`, imported or defined
  and exported. A value below it traps with code 16, "Shadow stack overflow"
  (`TrapCode::SHADOW_STACK_OVERFLOW`), which ends the call as
  `app_entry.TRAPPED`. The basedata layout makes the binary-module revision 6:
  older AOT binaries are refused and compiled at load.
- Service-name watches and awaits are one source for both runtimes,
  `src/shared/libsys/svc_watch.c` (#1116 step 2, doc 14 "Shared Sources"),
  selected by the coroutine runtime's define and written against a transport
  surface (`transport_wasm.h`, `transport_native.h`: intents, event handlers,
  transfer-buffer staging, ticks, the message view) that the sysfs owner
  helper can share. The WASM and native public records and entry points are
  unchanged; `libc.wlp`'s exports and `libc.a`'s defined globals are too. An
  `SVC_IPC_NAME_EVENT` naming no endpoint is not a bind in either runtime
  (#1133; the native copy reported it).
- The sysfs owner helper is one source for both runtimes,
  `src/shared/libsys/sysfs_owner.c` (#1116 step 3), over the same transport
  surface, which gained owned-buffer acquire/read/write/copy, a READ lend,
  opening a buffer a peer lent (checked against the requester, mapped on
  native), and a reply send. Stream serving stays WASM-only. The WASM helper
  refuses a render or stream request whose buffer the requesting sysfs did
  not lend (#1140; it read and wrote any buffer it could reach), and its
  init, add and unregister return packed codes (`WASMOS_ERR_LIBSYS_BAD_ARGS`,
  `WASMOS_NOMEM`, ...) where they returned -1 (#664). `libc.wlp`'s exports and
  `libc.a`'s defined globals are unchanged; `libc.wlp` imports
  `ipc_endpoint_owner` and `xfer_buffer_lent_by` for that check.
- The libsys event loop is one source for both runtimes,
  `src/shared/libsys/event_loop.c` (#1116 step 4, doc 14 "Shared Sources"):
  intents, handlers, dispatch (health probe, hangup rejection and hooks),
  endpoint and doorbell admission, the take rotation, timers and hooks are one
  body over the transport glue. The runtime sections keep how a loop waits:
  the WASM `poll` parks on the loop's select set, and the native `poll` never
  waits, leaving that to `park`. The capacities stay per runtime. The WASM
  loop's functions, `static inline` in `wasmos/libsys.h` before, are `libc.a`
  and `libc.wlp` functions under the same names and signatures, so `libc.wlp`
  exports `wasmos_sys_event_loop_*`, `wasmos_sys_event_*` and
  `wasmos_sys_intent_*`. The `wasmos_sys_wasm_*` forwarders stay, and the
  record layout is pinned by `test_wasm_event_loop_layout.c`. Both loops
  share one contract, and the native suite (`test_libsys_event_loop_native`)
  runs the WASM suite's cases:
  - request ids are 1..`INT32_MAX`;
  - a refused timer or hook is `WASMOS_ERR_LIBSYS_BAD_ARGS`;
  - a failing receive is passed over;
  - a NULL loop is refused with `WASMOS_ERR_LIBSYS_BAD_ARGS`.
  Native IPC futures answer `WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT` and refuse
  an `api` without `ipc_peer_await` (#1168), and the AssemblyScript
  `IpcFuture` answers `IPC_FUTURE_RESENT`. Zig guest manifests take the WASM
  runtime from `libsys_sources.wasm_runtime()`.
- Native `libsys` now includes a caller-storage, single-worker stackful
  coroutine core and local future/promise state. The target backend is x86-64
  SysV; an AArch64 AAPCS64 backend runs the same runtime behavior in native
  ARM64 host tests. It is currently linked by the native net-stack package and
  exposes matching C and Zig wrappers for spawn, async-task start, cooperative
  yield, await/resolve/reject, and join.
  Caller-owned `future_then` registrations schedule separate success/error
  callbacks through the runtime rather than invoking them inline, and return a
  caller-owned child future for value-transforming, rejection-propagating
  chains. Caller-owned `race`/`all` groups and variadic C macros provide
  first-outcome and all-success aggregation; once the group future settles the
  runtime unlinks the remaining source continuations, so group storage only
  needs to stay live until the group future settles, not until every input does.
  The host unit suite exercises both the C runtime and native Zig wrapper,
  including `asyncStart`, chained callbacks, slice-based `race`/`all`, and
  invalid slice contracts.
  Native `wasmos_sys_native_ipc_future_t` now adapts one non-blocking event-loop
  intent into a caller-owned future, copying its correlated reply before
  resolution; protocol callbacks reject error replies, while local cancellation
  discards late replies without cancelling transport work. Net-stack uses this
  path for its `virtio.net` service lookup and initial `NETDRV_IPC_LINK_GET`:
  native coroutines await their replies before installing the driver endpoint
  and binding the lwIP netif. Each bounded interface slot owns the caller
  storage for its link future/coroutine/stack, lwIP netif, and driver RX/TX
  transfer-buffer state. The link request is correlated by a second event loop
  on the dedicated driver-reply endpoint. RX/link notifications and RX/TX
  state-machine replies remain handler/default-dispatch paths. Address, admin,
  and DHCP control operations select an interface index and keep their state in
  that interface slot; the selector-less boot config still targets default.
  Its ELF entry is
  now libsys's generic `async_initialize`, which runs the service's
  `wasmos_async_main` callback in the root coroutine. Native kernel console
  callbacks stage output in higher-half kernel storage so a low driver-owned
  coroutine stack is never interpreted as a kernel physical alias. The normal
  QEMU halt smoke now requires the net-stack lwIP and service-registration
  banners, covering this root-coroutine-to-kernel-callback boundary. It has no
  timers, generic future cancellation, CQ wiring, or multi-worker scheduling.
- WASM `libsys` now includes the corresponding caller-storage stackless C
  coroutine/future/promise core. Its explicit resume-function state machines
  provide `async_start`, yield, await, join, deferred `then`, and `race`/`all`
  without trying to save a WASM C stack. Host unit coverage validates its
  scheduler and future contracts directly; an x86-64-host WARP fixture target
  compiles and runs the same core as wasm32. The shared
  `wasmos_sys_wasm_ipc_future_t` now promotes one non-blocking event-loop
  intent into a caller-owned future: replies are copied before resolution,
  protocol callbacks can reject them, send failures reject immediately, and
  local cancellation stops only reply tracking. Rust, Zig, and Go expose the
  corresponding event-loop/IPC-future records. AssemblyScript support remains
  deferred.
  The existing synchronous filesystem shims are unchanged; Go, Rust, and Zig
  now also expose an additive non-blocking FS-request entry point over that
  bridge. Its caller owns the request and referenced transfer buffer until its
  future settles.
  The Go typed async FS write stages its payload through the operation's own
  fixed-array storage before entering C: TinyGo delivers a null pointer when the
  address of a caller-supplied slice element (`&slice[0]`) is passed through a
  `//go:linkname` C function, so the source must be an array field for the
  pointer to marshal correctly. A single async write is bounded by one transfer
  buffer.
  Rust is now the first exception: its `coroutine` module links the C core and
  exposes method-based `Runtime`, `Future`, `Promise`, `Coroutine`,
  `Continuation`, and `FutureGroup` bindings; host Rust tests execute those
  methods against the same C implementation. Zig and Go now have matching
  wrappers. Zig exposes the `wasmos.coroutine`
  method wrapper and links the same C object into its WASM applications; its
  host wrapper test runs against the C core. Go exposes the same
  caller-storage API and its custom TinyGo target compiles and links
  `coroutines_wasm.c`; Go callback entries are wasm table addresses because Go
  has no portable C function-pointer value.
- The Go, Rust, and Zig hello examples all run as C-owned async applications
  (`RunAsyncApp` / `run_async_app` / `runAsyncApp` over
  `wasmos_sys_wasm_async_run`) that express their filesystem workflow as a typed
  FS promise chain (`open/read/write/close/unlink/stat_async` + `.then` /
  `.catch`).  The Rust and Zig builds link `service_runtime_wasm.c`, and unlike
  TinyGo both pass buffer pointers straight through the C boundary and use their
  own function pointers directly as continuation callbacks (no staging copy, no
  trampoline); their promise operations come from a fixed leak pool because the
  WASM targets are `no_std` / freestanding with no heap.
- Completion channels (docs/architecture/33-completion-ports.md) carry every
  fs request but the process manager's: client-owned SQ, CQ and
  result buffer, opened with a `BUFFER_BORROW_OFFER` of the open descriptor,
  rung through notify grants, one loop-form client per event loop
  (`src/libsys/common/chan.c`, `chan_wasm.c`, `chan_loop_wasm.c`; native
  kernel ops without reborrow, #1104). fs-manager reaches every backend over
  them and serves client channels: records taken off a client's SQ only when
  they can be forwarded (`FSMGR_CLIENT_INFLIGHT` 8 per context, CLOSE and
  sysfs stream READs exempt), the client's target forwarded to the backend,
  24 MiB of client channel windows (`FSMGR_CHAN_WINDOW_BYTES`), 4 channels a
  context. The libsys fs layer (`fs_wasm.c`) opens one fs channel per event
  loop with libc's params; libc, cli_file, keyring, logger, trust and the
  Rust, Go and Zig ports use it, and AssemblyScript carries its own port of the
  client and the layer (`src/libc/assemblyscript/chan.ts`, every AS module
  compiled with the threads feature). Every module linked with a maximum
  carries a 192 KiB channel allowance (`WASMOS_SDK_CHAN_MEMORY_ALLOWANCE`). The
  utilities and services that sent `FS_IPC_*` themselves are channel clients
  too (#1204, #1216). fs-manager serves `FS_IPC_*` as plain IPC to the process
  manager alone: anyone else's is answered once, `WASMOS_ERR_FS_NOT_AUTHORIZED`,
  with no record and no backend touched (`fsmgr_pending_ipc_admit`); its own
  `FSMGR_IPC_*` protocol and sysfs's owner protocol stay plain IPC. The
  backend link is control, data and sysfs's stream pool, and a backend
  admits the `fs.vfs` holder 3 channels (sysfs 19).
  `WASMOS_ERR_FS_CLIENT_INFLIGHT` is returned by nothing (#1062).

- WARP is the default and primary JIT/AOT backend and follows the ring-3
  execution model; internal modules can fall back to JIT if an embedded AOT
  payload cannot load.
- WARP compiler allocations no longer consume the fixed global kernel slab:
  its small-allocation pool grows from physical pages on demand and releases a
  completely unused page. This keeps JIT compilation independent of service
  metadata and transfer-buffer queue depth.
- The general kernel small-object slab (`kalloc_small`) grows on demand as
  well: when a size class's static free list is exhausted it carves a fresh
  physical frame (any address, reached through the physmap) into
  chunks and links them onto the free list, so kernel metadata (IPC select-set
  poll watchers, futexes, container nodes) is bounded by physical memory rather
  than a fixed count. A WASM application that registered a kernel select-set
  late in boot previously exhausted the fixed 64-byte class; its endpoint then
  carried no poll watcher, so a reply delivered to it never woke the waiter and
  the application blocked forever.
- WARP uses reserve-and-commit linear memory and the user virtual address
  model. Linear-memory metadata is rebound to live backing before
  pointer-validating hostcalls; memory is reclaimed correctly on process reap.
- The transfer-buffer object model is canonical: objects have an owner,
  explicit borrow/grant lifecycle, and `(buffer_id, ptr, len, offset)` ABI.
  Keep libc/libsys wrappers and the runtime's host calls in sync when changing it.
- Startup data is supplied through spawn-info buffers, not legacy entry args,
  in all five guest languages: C, Zig, AssemblyScript, Rust and Go each read the
  `wasmos_spawn_info_t` header (PM endpoint, tty, module count/index) and the
  argv blob from the buffer. Guest entry points take no arguments at all: the
  four entry-arg registers were removed from every `wasmos_main` and
  `initialize`, and native ABI 14 leaves `driver_api` as the only parameter of a
  native entry.
  Path spawning first recognizes `.wap`; executable-format brokers can return
  a validated `.wap` launch plan for other formats.
- Service discovery supports named services and class instances. Multi-instance
  providers must use unique class instances and unique concrete PM names.
- Hardware IRQ lines support multiple handlers. A line keeps up to
  `IRQ_SHARERS_MAX` sharers, dispatches to all of them, and reopens only when
  every sharer has acked — required because PCI INTx is wire-OR'd (QEMU puts
  virtio-net and virtio-rng on IRQ 11 together). Registration adds a sharer
  instead of replacing one, and process teardown releases a dying driver's
  routes. Two escapes bound the failure modes: acks past a deadline are
  force-completed so one wedged driver cannot disable a shared device, and a
  per-tick dispatch budget throttles a line whose assertion no sharer clears,
  logging `[irq] dispatch budget exhausted ... line=`.
- virtio-net and virtio-rng are both registered sharers of IRQ 11 and each
  services its own device from the IRQ event (reading the virtio ISR to de-assert,
  then acking to unmask). virtio-rng previously routed no interrupt and
  acknowledged the device from a `rng_fill` poll loop — and not at all on its
  timeout path — so the shared line stayed asserted between poll ticks, re-fired on
  every unmask, and livelocked the single-CPU config. Its completion wait is
  now the routed IRQ event on a dedicated endpoint (so it cannot swallow pending
  HRNG requests), with a timed wait left only as a safety net for a lost
  interrupt. It also acks on every main-loop pass, not just while a fill is in
  flight: on a shared line, withholding an ack keeps the line masked for the
  co-sharer too. The throttle no longer fires at all — the storm is gone at the
  source rather than contained.
- Select-set readiness is level-triggered. `ipc_select_wait` scans the watched
  endpoints' queues and notification counters before consulting the `ready_ep`
  latch, so the latch is only a wake hint and the queues are the authority. Two
  cases that previously stranded a message and parked its owner for good are now
  reported: a send that lands before `ipc_select_add` registers the watcher (the
  window a service opens between announcing itself ready and building its
  reactor's set), and two signals collapsing into the single latch slot. One
  endpoint is reported per wait, rotating from a per-set cursor, so a
  permanently readable endpoint cannot starve the rest of the set. A reactor
  that waits, consumes the endpoint it is handed, and waits again is therefore
  correct without re-polling its endpoints by hand.
- IRQ routing errors are packed `WASMOS_ERR_IRQ_*` codes (`BAD_LINE`,
  `NOT_AUTHORIZED`, `BAD_ENDPOINT`, `LINE_FULL`, `NOT_A_SHARER`), so a driver can
  tell a capability denial from a full line.
- The CLI's VT traffic runs through a single owned receive pump
  (`wasmos_sys_event_loop`): replies match pending requests by request id, pushes
  match registered handlers by type (`VT_IPC_INPUT_NOTIFY`), and anything
  unclaimed reaches a default handler that logs instead of dropping. It replaced
  per-call drain loops that consumed a message and discarded it when it was not
  the reply they wanted, which lost typed characters outright: a read that timed
  out left its request registered, and the next read discarded that reply on an
  id mismatch — `halt` at the prompt arriving as `alt`. The CLI's PM/FS paths still use blocking
  `ipc_select_one`, so it stays blind to input while a command runs.
- The ABI is single-sourced in four IDL files under `abi/` — `errors.yaml`,
  `hostcalls.yaml`, `opcodes.yaml` and `constants.yaml` — and every consumer of
  them is generated, not hand-written: the `HC_*` id enum, the WARP
  `WASMOS_SYMBOLS` link table,
  the WARP AOT symbol table, the ring-3 dispatch table,
  the per-subsystem opcode enums, and guest import bindings for all five
  languages. Each is compiled into the live kernel, the runtime and the AOT
  tool rather than kept as a parallel artifact. `quality` runs every generator
  with `--check` (output matches the IDL) and `--verify-source` (the IDL matches
  what the tree declares), so neither side can drift. Opcodes are
  endpoint-scoped, so values repeat across subsystems by design and the
  diagnostic lookup takes a subsystem id.
- Error and status codes are single-sourced in `abi/errors.yaml` and generated for
  C, Rust, Go, Zig and AssemblyScript; `gen_abi_errors.py --check` guards the
  checked-in output against IDL drift. Both axes are negative on error: the
  transport `wasmos_status_t` and the packed `(domain, code)` operation errors,
  where a code is the negative of `(domain << 16) | local_code`. A code is
  returned, compared and decoded as-is — `WASMOS_ERR_MAKE` / `_DOMAIN_OF` /
  `_CODE_OF` are the only places the sign is applied or removed, and
  `wasmos_frame_t`'s unsigned 16-bit fields are the wire encoding of a chain
  frame. Migrated onto it so far: LINMEM, FS and PROC (their `*_ERR_*` enums are
  gone), plus every bare `-1` that left a service in an IPC reply code arg. Bare
  `-1` survives in internal helper returns, where the `quality` lint flags it
  advisorily.
- The host-call surface itself is fully migrated: the runtime's link layer
  (`src/kernel/warp/link.cpp`) returns zero bare `-1`.
  Five domains carry it -- `kernel` (the shared boundary and authorization facts:
  NO_CALLER, BAD_POINTER, COPY_FAILED, NOT_AUTHORIZED, TOO_LARGE, UNALIGNED,
  NO_WINDOW, MAP_FAILED), `block`, `thread`, `env` and `framebuffer` -- while
  initfs reuses `fs` (plus a new `fs.NO_IMAGE`), boot needs nothing beyond
  `WASMOS_NOENT`, and generic argument shape stays on the transport axis. A
  subsystem domain holds only what is genuinely its own; anything a second
  subsystem would also need lives in `kernel`.
- The ring-3 syscall dispatcher's own refusals (`src/kernel/syscall.c`, #727)
  are codes from `abi/errors.yaml`. A missing caller is `kernel.NO_CALLER`. An
  unknown number, including any number with a bit above 31 set, is
  `kernel.UNKNOWN_SYSCALL`. A stray WARP return is `kernel.NO_RING3_CALL`.
  `process_wait` and `process_thread_spawn_user_internal` pass their own packed
  codes through. `WAIT` delivers the child's exit status in the secondary
  register, as `THREAD_JOIN` does. `MUTEX_TRY_LOCK` and `MUTEX_UNLOCK` pass the
  user-mutex layer's `-1` through (#740).
- Two host-call returns changed meaning during that migration, because `-1` had
  been used for something that is not a failure: `input_read` reports
  `WASMOS_AGAIN` when no key is queued, and `console_write` treats a zero-length
  write as a no-op success.
- The value-return rule (`src/kernel/hostcall_value.c`): a host call carries its
  result and its errors on one signed `i32`, so a success value with bit 31 set
  is read as an error. `hostcall_value_check` refuses a value that should have
  been small; `hostcall_value_counter` keeps a monotonic counter positive and
  wrapping at 2^31 so deltas survive. Applied to `block_buffer_phys`,
  `dma_map_borrow` and `sched_ticks` (which went negative at ~99.4 days of
  uptime at 250 Hz). Where no encoding can help, the call takes an out-parameter
  instead, as `io_region_in32` always had. The whole `io_in8`/`io_in16`/`io_in32`
  family now has that shape: `in32` because a 32-bit port read uses the full
  range, `in8` and `in16` because although a byte or a word cannot collide with a
  negative code, no caller read the sign -- each masked it off, so
  `io.NOT_AUTHORIZED` arrived as the `0xFF`/`0xFFFF` an absent device reads back
  and a denied capability was indistinguishable from missing hardware. The width
  of a value is therefore not the whole test; whether the caller can act on the
  distinction is. No host call carries a guest-chosen full-range value on the
  shared i32 any more: `thread_join` was the last, and the WASM threading family
  it belonged to has since been removed outright (below).
- The WASM threading host calls `thread_create`, `thread_exit`, `thread_join` and
  `thread_detach` are **removed**. They had no caller in any of the five guest
  languages, and the runtime design is why:
  a WASM instance serializes under `runtime_lock`, so guests get concurrency, not
  parallelism, and the concurrency story is coroutines + futures
  (docs/architecture/32 §52). `thread_yield` and `thread_gettid` STAY — the guest
  reentrant mutex spins on them. The kernel-side VM-thread machinery they were
  the only users of (`wasm_driver_spawn_vm_thread` and the runtime's thread-slot
  tables and entry trampolines) is deleted with them.

  Their ids were deleted rather than reserved, and the whole host-call id space
  renumbered densely. That shifts every later ring-3 syscall number and AOT
  rebind position, which is safe here only because there are no out-of-tree
  guests: everything is rebuilt from source, and the AOT cache follows on its
  own, since the `warp_aot` binary that embeds the table is part of every
  `.cache/warp_aot` key. The IDL header now states that rule instead of the previous
  append-only one.
- The native driver API (`wasmos_native_driver.h`, ABI 13) had the same defect on
  its own surface and was converted with it: `io_in8`/`io_in16` report the value
  through `out`, and `io_out8`/`io_out16` report an outcome rather than dropping
  a refused write silently.
- Three kernel components hold host-call logic outside the runtime's link
  layer: `block_buffer.c` (bounds arithmetic for the block bounce buffer),
  `hostcall_buffer.c` (filling a caller-supplied name buffer) and `kenv.c` (the
  environment store).
- The per-subsystem negative-int status vocabularies are gone: `XFER_BUFFER_ERR_*`,
  `NET_STATUS_*`, `GFX_STATUS_*`, `FONT_STATUS_*`, `RTC_STATUS_*`,
  `HRNG_STATUS_*` and `VT_SWITCH_ERR_*` are now the `xfer_buffer`, `net`, `gfx`,
  `font`, `rtc`, `hrng` and `vt` domains in `abi/errors.yaml`, and the headers
  that declared them include the generated `wasmos_status.h` instead. The
  duplicated status declarations (`font_ipc.h` ×2, `rtc_ipc.h` ×3, plus local
  copies in `rtc.ts`, `libui.ts` and `tetris.rs`) are collapsed onto the IDL; the
  headers remain duplicated only for opcode/struct content, which belongs to the
  opcodes IDL. Also migrated: `WASMOS_DMA_STATUS_*` -> the `dma` domain (a
  host-call edge the runtime returns to guests), and libsys' random-helper
  statuses onto `hrng`. What deliberately stays: `PM_SPAWN_INTERNAL_ERR_*`
  (internal by name), `WAMOS_SCRIPT_ERR_*` / `SCRIPT_BROKER_ERR_*` (service
  startup/exit statuses, not reply codes), and the transport `IPC_ERR_*` axis,
  which duplicates `wasmos_status_t` and is tracked separately.
- AssemblyScript consumes the generated status ABI: the AS app helper and the rtc
  driver build stage `abi/generated/assemblyscript/wasmos_status.ts`, which
  previously existed but was wired into no build. `tetris.rs` still declares its
  own success constant — a standalone single-file rustc crate with no module
  staging.
  The 4-frame cause chain is generated in every language but has no call sites
  yet — wrapping is unused, and an IPC reply can carry at most two frames in
  `arg0..arg3`, so a deeper chain needs a transfer buffer.

## Filesystems and Storage

- A block device describes itself with `wasmos_block_descriptor_t`
  (`src/drivers/include/wasmos_driver_abi.h`), carried in a transfer buffer by
  `BLOCK_IPC_IDENTIFY` and `DEVMGR_PUBLISH_BLOCK_DEVICE` rather than packed into
  message arguments. In both directions the buffer belongs to the **client** of
  the exchange: a filesystem driver acquires it and lends it to the backend for
  an IDENTIFY, and a block driver acquires it and lends it to device-manager for
  a publish. It reports backend, unit, partition slot, scheme,
  probed filesystem, sector size, a 64-bit LBA window, the GPT identity fields
  and the device's canonical id. The partition and GPT fields are defined but
  left zero: no partition table is parsed yet
  (`architecture/36-partition-manager-and-block-identity.md`).
- The device's identity is its canonical id string (`block:ata:0`), assigned by
  the PUBLISHING backend, and the `block` service class instance is an opaque
  FNV-1a 32 fingerprint of it. Nothing decodes attributes out of an instance;
  they are read from the descriptor. `src/libc/zig/driver.zig` mirrors the struct
  and the fingerprint for Zig backends, with both layouts and the hash vectors
  pinned at compile time on each side (`tests/unit/test_block_descriptor.c`).
- A filesystem driver receives `id=` in its startup arguments and fingerprints it
  to find its disk, so the id has exactly one producer. `blkinfo` names disks by
  canonical id, including for `--write`.
- The partition manager (`src/drivers/block/partition/`, Zig) is a `block`
  class client of every disk and a `block` class provider of every partition on
  them: a consumer cannot tell a partition from a whole disk. It probes GPT then
  MBR then nothing, publishes a descriptor per partition with the window in
  `lba_start`/`lba_count`, and forwards transfers with the LBA rebased onto that
  window and the sector count clamped to it. Each forwarded transfer stages its
  rewritten request descriptor in its own slot of the downstream request buffer,
  held until the disk replies, so up to eight transfers in flight never overwrite
  one another's descriptors. A disk with no table publishes
  nothing and is left alone, which is what keeps partition tables optional.
  It SUBSCRIBES to the `block` class and enumerates it second, so a disk whose
  driver registers later -- virtio-blk publishes well after the partition manager
  reports ready -- is probed when it arrives rather than missed for the rest of
  the boot. An arrival on its own endpoint is dropped, since every partition it
  publishes registers under that same class. The probe's disk reads are
  synchronous and run on the root task, so they block the process but not the
  loop's dispatch; each partition's class registration is asynchronous and
  finished on the message loop, because the process manager reads spawned
  modules from `/boot` through this process and cannot answer a registration
  while such a read is outstanding.
  `/user` mounts from a partition it names by GPT label
  (`architecture/36-partition-manager-and-block-identity.md` §2-§3).
- A disk's table can be RE-read. `PARTITION_IPC_RESCAN_REQ` reconciles the
  partitions published for one disk against what its table now says, and
  `partprobe <disk-id>` sends it; before this a table rewritten from inside the
  guest left every partition device as it was at boot. It is a diff, not a
  rebuild: an unchanged partition is left strictly alone apart from restating
  metadata that moved; one whose extent moved keeps its class instance and has
  only its descriptor restated; one the table no longer holds is retired.

  A move and a retirement run the same state machine, because neither may be
  applied to a partition a filesystem is mounted on -- every transfer is rebased
  onto the window, so moving one under a mount redirects writes the filesystem
  believes it placed. Both ask FS-MANAGER first, whose mount listing names each
  mount's backing device and is the only authority on the question: the device
  manager's `active_service` is never set, and the volume manager's CLAIM covers
  only devices it recognised a filesystem on -- a partition whose probe failed
  carries no volume, mounts anyway, and read as unheld until CI retired one out
  from under a live mount. Any answer that is not a mount table is "cannot tell"
  and refuses. A retirement then withdraws the device from the device manager
  and unregisters it from the `block` class, in that order. Replies are matched
  on sender as well as request id, since an id alone is a number to guess. No
  stage is waited for, so the rescan's reply is deferred until the last change
  settles. An UNREADABLE table aborts the
  rescan rather than retiring everything, which is the distinction a first probe
  does not need.
- `fs_fat` CLAIMS the volume it mounts and releases it on shutdown, which it
  never did. Only `fs_wfs` claimed, so a FAT volume could be reformatted by
  `mkfs.wfs` under its own filesystem or checked by `fsck.wfs` mid-write. The
  claim's reach is narrower than it looks and is now stated as such: it records
  that someone ANNOUNCED a mount, which coincides with "is mounted" only while
  every user announces and only where a volume exists to announce about.
- Both filesystem drivers release that claim only when the mount is actually
  ending. They released it before checking who sent the UNMOUNT, so any client
  that could reach the backend through the `fs.backend` class could clear the
  claim on a live mount with a request the driver then refused -- leaving it
  looking unheld to all three consumers. Both also look the volume up across the
  volume manager's full capacity rather than the first eight, and resolve its
  endpoint ONCE: the release runs inside the reactor, and the lookup blocks on
  the endpoint where outstanding block replies land, discarding whatever is not
  its own.
- `driver.ClassRetire` (`src/libc/zig/driver.zig`) is the guest path to
  `SVC_IPC_UNREGISTER_CLASS_REQ`, which the kernel has had since the device
  manager's unpublish landed but nothing could send. Asynchronous, unlike every
  other wrapper in that file: its caller is an async service whose own message
  loop produces the replies its peers owe it.
- The volume manager (`src/services/volume_manager/`, Zig) publishes a `volume`
  class for every device that holds a filesystem, which is the question the
  `block` class cannot answer: a partition-table entry may hold no filesystem and
  a disk with no table may hold one. It subscribes to `block`, reads a 4 KiB
  prefix from each device's own LBA 0, and runs the recognisers over it. A device
  carrying a GPT or an MBR publishes NO volume -- its partitions are separate
  block devices and get their own -- while a device with no table and no
  recognised filesystem still publishes, as `fstype=unknown`. On a normal boot
  that is three volumes: the ESP (`fat`, labelled `QEMU VVFAT`), `/user`'s
  partition (`fat`, labelled `USER`), and the raw WFS disk (`wfs`, whole device,
  the case no partition rule can reach).
- The recognisers (`src/services/volume_manager/recognise*.zig`) identify FAT and
  WFS from a bounded prefix with no I/O, one file per format the way `libblkid`
  keeps `superblocks/`. Precedence lives in one ordered table rather than in each
  recogniser. Host-tested against images captured from real writers -- macOS
  `newfs_msdos`, QEMU vvfat, `mkfs_wfs`, `make_gpt_image.py` --
  in `tests/unit/fixtures_disk_images.zig`.
- Mount policy reads volumes. `SUBSYSTEM=="volume"` matches `ATTR{fstype}`,
  `ATTR{label}` and `ATTR{uuid}`. `/wfs` and `/vwfs` both mount from fstype plus
  uuid -- naming no disk, unit, backend, partition or transport. `/wfs` is the
  case the block layer could not express at all: the WFS image carries no
  partition table, so nothing publishes a partition for a rule to match. The two
  rules differ ONLY in identity, which is what makes a transport not part of a
  volume's identity; before that, `/vwfs` had to say `DRIVER=="virtio-blk",
  ATTR{unit}=="48"`.
  `ATTR{uuid}` takes the FORMAT's bytes in on-disk order at the format's own
  width -- sixteen for WFS, four for a FAT serial -- and is a separate parser from
  `ATTR{partuuid}`/`ATTR{type}`, which keep GPT's mixed-endian field order.
  `ATTR{label}` is the FILESYSTEM label and is not `ATTR{partlabel}`; the rule
  engine refuses a rule that uses either on the other's subsystem. The filesystem
  driver is handed the BACKING block device's id, backend and unit, because a
  driver mounts a device and the volume is what chose it. `/user` still matches on
  a partition label (`architecture/37-volume-manager.md` §4).
- The partition and volume managers are INITFS payloads, spawned from the
  bootstrap rules ahead of every disk driver, and no longer staged on the ESP.
  That breaks the bootstrap circle: spawned from the boot rules, which load off
  `/boot`, nothing they published could ever select `/boot`. Their startup sweeps
  now find nothing and every disk is probed as its driver publishes it, so the
  `block` class subscription is the only discovery path rather than a supplement.
  (`architecture/36-partition-manager-and-block-identity.md` §2).
- `/boot` mounts from `SUBSYSTEM=="volume", ATTR{boot}=="1"`, so NO mount rule
  names a disk. The bootloader reads the MEDIA/HARDDRIVE node of its own device
  path into `boot_info` (version 5), the kernel publishes the LBA range as the
  `boot.partition` kernel-environment variable, and the device manager marks the
  volume whose backing partition covers it with `VOLUME_DESCRIPTOR_FLAG_BOOT`.
  `env_get` carries it rather than a host call of its own: one string, read once,
  by one service. `fat_try_parse_mbr` is deleted -- the partition manager is the
  only partition-table reader left (`architecture/37-volume-manager.md` §10).
- The system runs from the system volume `/wasmos`
  (`architecture/42-system-volumes-and-search-paths.md`, steps 1 and 2,
  #1254, #1255). The
  build stages `wasmos/` beside `esp/` from the ESP's own plan minus the boot
  loader, kernel, command line, initfs and `startup.nsh`, formats it into
  `wasmos.img` (`mkfs_wfs --populate`, uuid `WASMOS_UUID`, sized from the tree
  at build time), and writes `system.volume=<uuid>` into `kernel.cmdline`.
  device-manager marks the volume carrying that uuid with
  `VOLUME_DESCRIPTOR_FLAG_SYSTEM`, and the initfs rule
  `ATTR{fstype}=="wfs", ATTR{system}=="1"` mounts it through fs-manager with
  the initfs copy of fs-wfs, which every WFS mount now uses
  (`/init/system/drivers/fs_wfs.wap`). `virtio_blk` is in the x86_64 initfs
  with its PCI rules in the initfs rules, as on aarch64. The harness and the
  run targets attach `wasmos.img` over virtio-blk at slot `0x19`
  (`block:virtio-blk:200`) on both architectures, the harness as
  `snapshot=on` (`tests/test_wasmos_volume.py`). Kernel init waits for
  `/wasmos` and spawns `/wasmos/system/services/sysinit.wap`; a boot whose
  `/wasmos` never mounts logs the `system.volume` uuid and panics with
  `init_no_system_mount` after 60 s. device-manager loads its system rules
  from `/wasmos/system/devmgr/rules` once `/wasmos` and `/boot` are both
  mounted (the load replaces the bootstrap tables, so neither mount rule may
  be pending) and resolves a relative `RUN+=` under `/init/`, then
  `/wasmos/`. Every system path in the sources, `sysinit.rc`, the CLI's
  `PATH` and the library search is `/wasmos/...`; the keyboard configuration
  is `/wasmos/etc/keyboard` (#1239). A test that changes the system's files formats a private
  image from a copy of the staged tree (`QemuConfig.volume_prepare`,
  `prepare_system_image`), about half a second per session on aarch64.
  device-manager discards a `VOLUME_DESCRIPTOR_FLAG_BOOT` or `_SYSTEM` a
  volume publisher sets; both are its own verdicts (#1268, #1269).
- `/boot` is read-only and holds only the bootstrap set
  (`architecture/42-system-volumes-and-search-paths.md`, step 3, #1256): the
  EFI loader, `kernel.elf`, `kernel.cmdline`, `initfs.img` and `startup.nsh`,
  about 10 MiB (81 MiB before). Both staged trees are pruned; the harness reads
  `wasmos-plan.json` for switched-off packages. A mount is read-only through one
  key, `ENV{RO}="1"` on a device-manager rule naming `ENV{FSTYPE}` (beside
  `RUN+=` it refuses the line), `ro=1` in a mount descriptor
  (`mount -t fat -o ro`) and among the driver's startup arguments
  (`architecture/18-filesystem-stack.md`, "Read-Only Mounts"); fs-manager
  refuses it for a type without a read-only mode (`fs.MOUNT_FSTYPE`), and
  fs-fat refuses every request that would change the volume with
  `fs.READ_ONLY` when it arrives, its block layer sending no write or flush.
  The initfs rule and the system rules' copy mount `/boot` that way. The
  harness and the run targets attach the ESP as
  `format=raw,snapshot=on,file=fat:<esp>`, so vvfat never carries a guest write
  (#676); no run attaches `fat:rw:`. `isolate_esp` and `esp_prepare` are gone:
  sessions share the ESP, a session with `kernel_options` (every aarch64
  session, for the diagnosis doorbell) boots a private copy. The FAT write
  tests and their fixtures (`userfs/smoke.txt`, `userfs/large.txt`) are on
  `/user`; `tests/test_boot_read_only.py` checks the bootstrap set and the
  refusals. #858 is narrowed, not closed: the kernel, its command line and the
  initfs refuse writes, while the keys, device rules and `sysinit.rc` are on
  `/wasmos`, which is writable and has no per-path write authorization.
- The examples and probes are on their own volume, `examples.img` at
  `/examples` (`architecture/42-system-volumes-and-search-paths.md`, step 4,
  #1257), laid out by role: `hello/` (the language and SDK hellos), `apps/`
  (doom and the app-registry fixtures), `probes/`, `lib/` (example and probe
  libraries); bundled apps, `gfx_smoke` and `rsa-test.pem` stay on `/wasmos`.
  An `install()` destination under `/examples/` stages into `examples/`, which
  `mkfs_wfs` formats under `EXAMPLES_UUID`; a rule the build appends to the
  system rules mounts it, writable and not boot-critical (a boot without it
  reaches the prompt; `require_prompt` waits for the mount when the image is
  attached). virtio-blk slot `0x18` (`block:virtio-blk:192`) in the harness
  (`examples_image`, `WASMOS_EXAMPLES_IMAGE`, `examples_prepare`) and the run
  targets; Bochs boots without it. `WASMOS_EXAMPLES_VOLUME` (default on) gates
  the volume, the probes, the basic examples and doom, and the `/examples`
  segments of the CLI's `PATH` (`/examples/hello:/examples/apps:/examples/probes`,
  after the system directories), `APP_PATH` and its appreg and workbench
  fallbacks (`/examples/apps`). appreg runs one more pass when `/examples`
  mounts; its first pass waits for `/user` alone. `/examples/lib` is an
  interim fixed library directory after `/wasmos/system/lib` and `/user/lib`,
  at spawn
  (`src/kernel/process_manager_lib_search.c`, unit-tested in both
  configurations) and in `dlopen`'s bare-soname search, until `LIB_PATH`
  (#1262). sysinit starts the chardev tutorial client from its initfs copy.
  fs-wfs names its mount in `fs.backend registered mount=<path>`, which tests
  use to pick a WFS instance (`tests/test_examples_volume.py`).
- The partition manager's disk table, arrival queue, rescan table and
  class-enumeration buffer grow as disks arrive, and so does the backend table
  it shares with the volume manager (`backends.zig`, #1321). The examples disk
  makes five disks on either architecture, and the fixed four-disk tables left
  the fifth unprobed. `MAX_PARTITIONS` and the mount-listing buffer remain
  fixed (#1278).
- Two unbounded waits are bounded, both exposed by `/boot` mounting later from a
  volume than from a disk rule. The kernel's broker self-test blocks on a
  readiness broadcast instead of polling the process table on every dispatch, and
  `pm_recv_fs_reply` gives up on a deadline instead of parking the process manager
  forever when a filesystem dies mid-mount.
- The partition proxy REBORROWS a client's transfer buffer to the disk backend.
  Forwarding the client's own `dst_borrow_id` gave the backend a handle nothing
  resolved for it, because a borrow is held per context: a partition mounted (the
  mount path uses the caller's own block buffer) and then failed its first FILE
  read with fs.IO. `xfer_buffer_reborrow` mints the backend a handle within the
  proxy's rights, narrowed to the transfer's direction and dropped when the reply
  arrives (`architecture/36-partition-manager-and-block-identity.md` §2).
- A mounted volume is CLAIMED, and `fsck.wfs` refuses one. `fs_wfs` claims the
  moment its mount completes and releases at the start of shutdown; `fsck.wfs`
  asks the volume manager before it reads a block, and refuses both a claimed
  volume and one it cannot ask about -- no volume manager, or no volume on that
  device. `--force` overrides and says the findings may be races. Advisory on both
  sides: the volume manager is not in the I/O path, and nothing beneath the tool
  refuses a second client since the block layer's per-unit arbitration was
  removed. `fs_fat` does not claim yet
  (`architecture/37-volume-manager.md` §5).
- `fs-manager` is the VFS endpoint and routes `/init`, `/boot`, and `/user`.
  `fs-init` serves initfs; FAT backends mount block volumes for `/boot` and
  optional `/user`.
- A `READ_PATH` of an empty file is a successful read of 0 bytes
  (`FS_IPC_RESP`, `reply[0]` 0); only a backend count past the requested
  capacity is `WASMOS_ERR_FS_RANGE` (#1241; `fs_manager_read_path.c`,
  host-tested in `test_fs_manager_read_path`). The vt reads an emptied
  `/wasmos/etc/keyboard` as a configuration naming no layout and logs a
  read failure of it as one; keyring reports an empty CA bundle as empty, and
  net-stack takes one for no trust store without retrying.
- fs-manager never waits on a backend, and reaches every backend only over
  completion channels (docs/architecture/33, "The backend link";
  `fs_manager_link.c`, host-tested in `test_fs_manager_link`). Per backend
  endpoint it opens a control, an ipc and a data channel, plus up to 16
  stream channels for sysfs READs, once, at the backend's first sighting.
  Every request it sends a backend -- a relayed client request, the
  open/read/close of a `READ_PATH`, a `READDIR`, a chdir's STAT, a mount
  point's MKDIR, a backend-identity pull, an unmount's quiesce -- is a record
  in `fs_manager_pending.h` with one submission outstanding, completed or
  advanced in that submission's callback. Paths ride the SQ record; a client
  buffer is the request's target, reborrowed once per (buffer, backend) by the
  channel library. Nothing on the link is refusable, so there is no release
  endpoint and no retry. A backend's end or class REMOVE ends each of its
  submissions once with `WASMOS_ERR_FS_BACKEND_IPC`; a client's hangup leaves
  its requests to complete unanswered, closing a file that was opened for it.
  The record table grows from the heap with 64 records reserved for the
  process manager; an `FS_IPC_*` request any other process sends as plain IPC
  is refused `WASMOS_ERR_FS_NOT_AUTHORIZED`, and a channel client holds at
  most 16 sysfs stream READs (`WASMOS_ERR_FS_STREAM_LIMIT`). `WASMOS_ERR_FS_BUSY` is final everywhere.
  Every process-manager request is answered within 15 s
  (`FSMGR_PM_REQUEST_TIMEOUT_MS`). Remaining synchronous: the startup
  registration of `fs.vfs` at the PM (TODO(#139)). fs-manager serves client
  channels beside plain IPC; the libsys fs layer and every language port are
  channel clients, and the direct plain-IPC clients move in PR 4 (#1062).
- The backend of every mount fs-manager places is a supervised unit,
  `<driver>@<mount>` (`fs_wfs@/wfs`, `fs_tmpfs@/home/user`, restart=on-failure),
  submitted rather than spawned (`fs_manager_units.c`, host-tested in
  `test_fs_manager_units`). A killed backend is restarted and its mount returns
  when the successor registers; its open files are lost. An unmount quiesces the
  backend, waits for its end, retracts the unit and only then answers, so the
  path can be mounted again at once. A mount not registered within 15 s is
  refused `WASMOS_ERR_FS_NOT_READY` and its unit retracted
  (`tests/test_fs_backend_supervision.py`). `/init` and `/boot` are not
  fs-manager's mounts and stay as they were.
- Every libc binding reports a refused FS request with the packed
  `WASMOS_ERR_FS_*` code its completion carries, and every code is final,
  `WASMOS_ERR_FS_BUSY` included (#653): Go returns the code as a negative
  `Error`, Rust as `Error::Fs(code)`, Zig as the named error `abi/errors.yaml`
  generates for it (`error.FsNotFound`, from the per-domain error sets in
  `wasmos_status.zig`, merged as `DomainError` so a backend's own relayed code,
  such as sysfs's `HrngNotReady`, is named too), and AssemblyScript keeps its
  null / false results with the code in `fsLastError()`
  (`tests/unit/test_fs_request.{zig,rs,go}`, `tests/unit/test_as_fs_request.ts`).
  The SDK stages the generated `wasmos_status` file beside the Go and Zig
  bindings, which import it. The asynchronous fs requests report the same way
  (#655): `wasmos_sys_wasm_fs_request_t` rejects with the completion's code or
  the channel's, and `fs_operation_finish` reports a rejected request's code
  instead of its zeroed reply (`tests/unit/test_wasm_coroutine.c`).
- libsys names its own refusals with the `libsys` error domain (id 42) instead
  of a bare -1 (#658), in the WASM and native event loops, the AssemblyScript
  loop, the IPC futures and the blocking helpers:
  - `BAD_ARGS`, `INTENT_TABLE_FULL`, `DUPLICATE_REQUEST_ID` and
    `HANDLER_TABLE_FULL` from the event loop and intents;
  - `RECEIVE_FAILED`, `NO_REPLY`, `UNEXPECTED_REPLY`, `NOT_REGISTERED` and
    `PATH_TOO_LONG` from the request helpers;
  - `BAD_FUTURE_STATUS` for a future rejected with a non-negative status.

  A host call's code (a send, a transfer-buffer call, a native receive) and a
  peer's code (the PM's PROC_IPC_ERROR arg1, the filesystem's FS_IPC_ERROR) are
  passed on unchanged, so a failed intent send rejects its future with the
  send's status (`tests/unit/test_libsys_event_loop.c`,
  `test_native_ipc_future.c`, `test_wasm_coroutine.c`, `test_as_eventloop.ts`).
  The sysfs owner, the coroutine runtimes, the native service-registry helpers
  and libc's `ipc.h` still return -1 (#664).
- A directory listing is written into a buffer the client owns and lends
  fs-manager WRITE, one reply per chunk with the cursor of the next
  (`FS_IPC_READDIR_REQ`; backends via `wasmos/fs_listing.h` and Zig
  `driver.FsListing`); every libc binding reads it that way, Go's `ReadDir` in
  4 KiB chunks (#627). `FS_IPC_STREAM` (four bytes per message) is retired: a
  large directory filled the client's 32-message endpoint, fs-manager's
  yield-retry did not let the lower-priority app drain it, and the rest of the
  listing was dropped -- explorer's large-directory test failed every run on a
  local single-CPU WARP boot (#406). fs-manager and every backend check that the
  listing buffer was lent by their requester (`xfer_buffer_lent_by`).
- FS backends hold NO working directory. `FS_IPC_READDIR` carries the directory
  to list, `FS_IPC_CHDIR` is client-to-fs-manager only, and fs-manager validates
  a chdir with `FS_IPC_STAT_REQ`. Removed from all four backends (fs-tmpfs,
  fs-wfs, fs-fat, fs-init) along with their per-client tables. This deletes a
  CHDIR round trip before every listing, and the cross-request ordering
  constraint that made a listing depend on the previous request -- which was the
  one protocol obstacle to fs-manager serving requests concurrently, as it now
  does.

  Two defects surfaced and were fixed with it, both pre-existing and both about
  the STAT reply's mode, which is now contractually required to carry the file
  TYPE bits: WFS reported the on-disk permission bits with no type, so `S_ISDIR`
  on a WFS path was false for every directory; and fs-init implemented no STAT at
  all. FAT additionally could not stat its own mount root, which has no on-disk
  entry.
- A mount can be REMOVED. `FSMGR_IPC_UNMOUNT_REQ` names it by the absolute path
  it occupies, refuses with `WASMOS_ERR_FS_MOUNT_BUSY` while a deeper mount or an
  open file is still inside it, quiesces the backend
  (`WASMOS_IPC_SHUTDOWN_REQ` / `WASMOS_SHUTDOWN_REASON_UNMOUNT`) and drops it.
  The mount POINT stays, so the covering filesystem's content at that path
  becomes visible again -- shadowing now demonstrated in both directions
  (`tests/test_vfs_root_mount.py::VfsUnmountTest`). A client whose working
  directory is under the mount also makes it busy, as on Linux. That is sound
  because fs-manager releases a client's state when its process ends
  (`WASMOS_IPC_HANGUP`), including a spawned child that only inherited its
  directory (`ipc_context_watch`). The files an ended client left open are
  closed on their backends, which key open files by the sender's context. The
  backend process itself survives its unmount.
- A mount can be ESTABLISHED at runtime. `FSMGR_IPC_MOUNT_REQ` carries a
  `type=`/`mount=`/`source=` descriptor; fs-manager validates it and has the
  process manager spawn the driver, which is handed `mount=` (and `id=<source>`)
  as startup arguments -- the same contract a device-manager rule's `ENV{MOUNT}`
  uses, so placement is one mechanism from either direction. Types: `tmpfs`,
  `fat`, `wfs`; a source is required for the two with a device.

  The reply is DEFERRED and must be: the process manager reads the driver module
  through fs-manager, so an fs-manager blocked on the spawn reply is the one
  service unable to answer that read, and the spawn fails with "the filesystem
  never answered". This was measured, not anticipated -- the first implementation
  blocked and deadlocked exactly there. One mount is in flight at a time
  (`WASMOS_ERR_FS_BUSY` otherwise).
- Boot-rule mounts are fs-manager's, not the device manager's. A
  `SUBSYSTEM=="boot"` rule now names `ENV{FSTYPE}` instead of `RUN+=`, and the
  device manager sends `FSMGR_IPC_MOUNT_REQ` for it rather than spawning the
  driver itself; the rule states policy and fs-manager picks the module. That
  makes fs-manager the PARENT of the backend it starts, which is what a later
  enforcement kill for a wedged mount needs (`handle_kill` requires
  `parent_pid == caller->pid`). The request is fired and matched later on the
  device manager's own `mount_reply_endpoint` -- blocking there would hold the
  device manager's query endpoint shut for a whole driver bring-up.

  Every rule mount is placed this way: `/home/user`, `/wfs/nested`, `/user`,
  `/wfs` and `/vwfs`. `/init` and `/boot` stay where they are, for the reason
  they cannot be unmounted at all: `/init` is the kernel's boot-module spawn and
  `/boot` holds the driver images every other filesystem is loaded from.
- `id=` is the ONLY device token a filesystem driver is given. `fs_fat` validated
  a `driver=`/`unit=` pair at startup and then never read it again; `fs_wfs` built
  its service name and `fs.backend` class instance out of `unit=`. Both are gone:
  a driver resolves its block server from the id's class instance and reads the
  backend and unit off the descriptor it IDENTIFYs, so one place spells a disk and
  it is the publisher.

  Both now derive their class instance from the MOUNT PATH, as `fs_tmpfs` always
  did, which closes a defect that was tracked as a TODO in `fs_wfs`: a path is
  unique by construction because fs-manager refuses a second mount at one, while a
  unit is backend-local and a partition reports the unit of the disk beneath it --
  so two partitions of one disk, or ATA unit 2 against a virtio-blk device at slot
  0 function 2, derived ONE instance and the second registration was refused with
  its mount never appearing. `wasmos_class_instance_fingerprint()` is the generic
  form of `wasmos_block_fingerprint()`, mirroring `driver.zig`'s `fingerprint()`.
- `FS_BACKEND_CAP` is 16, up from 8. A default boot uses seven mounts, so the old
  ceiling left room for exactly one runtime mount; exhaustion is now reported
  instead of dropping a started filesystem silently.
- `mount` and `umount` are utilities under `/system/utils`, not shell built-ins:
  `mount` was extracted from the CLI so the table always comes from the service
  that owns it. `mount -t <type> <path> [source]` places one; bare `mount`
  reports the table.
- `fs-tmpfs` (`src/drivers/fs/tmpfs/`, Zig) is a read-write filesystem held in
  its own linear memory, reporting `FSMGR_BACKEND_PSEUDO` + `FS_TYPE_TMPFS`. It
  is a general in-memory filesystem, not a root-specific one: the mount comes
  from the `mount=` startup argument and defaults to `/`, the class instance is a
  FINGERPRINT of that path, and a second instance mounted elsewhere has its own
  separate contents. The kernel's init sequence spawns the root instance between
  `fs-manager` and `fs-init`, so it exists before any volume mounts.
  Capacity is a fixed 192-entry node table over a block pool that GROWS in 32 KiB
  chunks taken from `memory.grow`: 16 KiB of static data, an 8 MiB ceiling, and
  an instance storing nothing costs a table of null pointers. A chunk is never
  moved or freed, so a block index stays stable. The manifest's `max_memory` must exceed `initial_memory` or
  `memory.grow` is refused and the pool cannot grow at all. Contents are not
  persisted. Implements OPEN/READ/WRITE/SEEK/CLOSE/STAT/READDIR/MKDIR/
  RMDIR/UNLINK/RENAME/SYMLINK, with links as a node kind of their own. The namespace and storage core is split into
  `fs_tmpfs_store.zig`, which depends on the guest only through a `chunk_source`
  seam and is therefore unit-tested on the host
  (`tests/unit/test_fs_tmpfs_store.zig`, 36 cases, run by
  `run-kernel-unit-tests`); the IPC layer above it needs a running guest.
  `NAME_MAX` is 255, matching `WFS_NAME_MAX`, so a filename valid on another
  mount is creatable on a tmpfs; the node table costs 50 KiB for that parity.
  `FSMGR_PATH_MAX` (1024) bounds the working directory a client can hold and
  every path `fs-manager` routes, on every mount alike.
- Symbolic links (#338; `architecture/18-filesystem-stack.md`, "Symbolic
  Links"). A backend stores a link and never follows it: its walk answers
  `FS_IPC_SYMLINK_REDIRECT` with the target in `fs-manager`'s path buffer, and
  `fs-manager` splices, normalizes (`..` lexical), re-routes and resends, up to
  40 hops (`SYMLINK_LOOP`), so a link leads across mounts. READLINK is a
  following STAT whose final-component redirect is the answer.
  `FS_PATH_NOFOLLOW` rides OPEN and STAT (`O_NOFOLLOW`, `lstat`). CHDIR commits
  the PHYSICAL path; the CLI keeps the logical one (`pwd`, `pwd -P`, `cd -P`,
  `$PWD`), and `ls` prints `name@ -> target`. libc `symlink`/`readlink`/`lstat`
  in C, Zig, Rust, Go and AS; `ln -s`. Links live on tmpfs and WFS: WFS stores
  one as a `WFS_TYPE_SYMLINK` object (§20; target inline up to 144 bytes, in
  extents beyond, one transaction), its walk redirects at a link, fsck.wfs
  rejects an empty target, and the host `mkfs_wfs` records host symlinks
  (`scripts/wfs/hello-near`, `hello-far`). FAT and initfs answer SYMLINK with
  UNSUPPORTED (opt-in mfsymlinks is #625). MOUNT, UNMOUNT and RENAME
  resolve their paths first, with the one resolving STAT CHDIR
  and READLINK use (`pending_resolve`): a mount through a link is placed on
  its target, and a rename whose paths start on two mounts but resolve onto
  one is done (#628, #632). The explorer,
  file chooser and desktop show a link as what it leads to (#629): each link
  of a listing is STATed, following it, before the listing shows; a link to a
  directory is a folder, and every link carries the link arrow
  (`UI_BADGE_LINK`, bottom-left corner, beside a trust padlock).
  Validation: `tests/test_symlinks.py`, `tests/test_wfs_symlinks.py`
  (filesystem battery; a WFS link into the `/wfs/nested` tmpfs, unmount, fsck,
  remount), `test_fs_manager_path` splice cases, `test_cli_path`, tmpfs store
  cases, `test_wfs_namespace` and `test_wfs_populate` link cases.
- sysfs (#639; `architecture/40-sysfs.md`), implementation order steps 1-5,
  and step 6's owner streams and `tty`.
  `fs-sysfs` (`src/drivers/fs/sysfs/`, Zig, async) is mounted at `/sys` by a
  device-manager rule (`fs_sysfs@/sys`, `FS_TYPE_SYSFS`, `mount` lists it as
  `fs-sysfs`) and serves the names owners register; values are rendered by the
  owner at every OPEN into a sysfs-owned buffer lent READ|WRITE, held as the
  descriptor's snapshot until CLOSE (64 at most, then `FS_BUSY`), with a 5 s
  owner deadline (`OWNER_TIMEOUT`). DIR, LEAF, LINK (a real redirect) and
  LISTED_DIR (LIST paged by cursor, LOOKUP per name) are served; an owner's
  STREAM and WRITABLE are refused as unsupported; every write but null's is
  `FS_READ_ONLY`. Owner
  protocol on a second endpoint registered as `sysfs` (class `sysfs`):
  REGISTER (owner-owned descriptor, whole-or-nothing, idempotent replay),
  UNREGISTER, sweep on the owner's hangup. Entitlement: `CAP_SYSFS_REGISTER`
  plus the path table (`devices` devmgr.inv, `devices/char/tty` vt, `units`
  supervisor, `mounts` fs.vfs, `services`/`class`/`proc` the process manager,
  `gfx` the compositor, `test` sysfs.test), service names resolved by a deferred PM lookup. Built in:
  `version`, the directories `devices` and `devices/char`, and the streams
  `null` (EOF; takes and discards writes), `zero` and `urandom` (one
  `HRNG_IPC_GET_BYTES_REQ` to the `hrng` provider per READ, found by an async
  class subscribe + enumerate; `HRNG_NOT_READY` without one), all `S_IFCHR`
  size 0. `sysinit.rc` links `/dev -> /sys/devices/char`. Owner helper in
  libsys (`src/shared/libsys/sysfs_owner.c`, one source for the WASM and the
  native runtime, #1116): class subscribe +
  enumerate, one request in flight with the rest queued in order in an
  owner-owned transfer buffer, one subtree per REGISTER (a refusal costs that
  record alone), replay on every sysfs ADD and after an entitlement timeout,
  LEAF renders by token (LIST/LOOKUP refused), only from a buffer the
  requesting sysfs itself lent (#1140), and packed refusal codes. Its native
  counterpart (`wasmos_sys_native_sysfs_owner_*`, #1070) keeps that contract on
  a native event loop of its own, maps each render buffer only for the render
  and serves no streams. The gfx compositor uses it on an
  endpoint and loop of its own, parked with its gfx endpoint in one select
  set, for `gfx/pointer` (the pointer's position, "x y", rendered from the
  compositor's own state at OPEN); the QEMU tests read it back before every
  click (`GuestPointer`, #611). device-manager (`device_manager_sysfs.c`,
  `sysfs.register`) registers `devices/{pci,acpi,block,volume}` from its record
  tables -- pci `0000:BB:DD.F` (vendor device class subclass prog_if irq bars),
  acpi `HID.n` (hid class irq windows), block and volume by canonical id (size
  block_size partition fstype label / size fstype label uuid) -- registers each
  record on publish, unregisters a retired block device or volume (slot
  generation in the token); its owner endpoint is in every select set it
  parks on, so a render wakes any wait. fs-manager (`fs_manager_sysfs.c`,
  `sysfs.register`) registers `mounts/<n>` (path type source backend_pid) on
  each backend registration and unregisters it on unmount or the backend's
  REMOVE; `<n>` is `fs_backend_t.mount_id`, counted from 0 and never reused,
  which is the token's identity; its owner endpoint joins the main select set
  and is served at the top of every turn, so the fs-manager -> sysfs ->
  fs-manager render of a `/sys/mounts` read is answered while the read is
  pending. The class lookup at start records each backend's pid, so
  `backend_pid` is right for every mount. The supervisor
  (`supervisor_sysfs.c`, `sysfs.register`) registers `units/<unit>` (state
  restart pid exit) on admission and unregisters it on release; the directory
  is the unit name with `/` as `%2F` and `%` as `%25`
  (`sv_unit_sysfs_name`), the token carries the never-reused unit id; its
  owner endpoint is added raw to the event loop's select set and drained after
  every poll. Renders are `fsmgr_backend_render` and `sv_unit_render`, both
  host-tested (`test_fs_manager_backends`, `test_supervisor_unit`).
  fs-manager's four start-up calls to the process manager stay synchronous
  (TODO(#139) in `initialize`). The process manager (`process_manager_sysfs.c`,
  in the kernel) speaks the protocol itself: its context is granted
  `sysfs.register` at start, it subscribes an owner endpoint of its own -- in
  the select set its loop parks on, drained every turn -- to the `sysfs` class
  it keeps, and registers `services/`, `class/` and `proc/` as LISTED_DIRs with
  each sysfs that appears, from a buffer it owns and lends READ. Everything
  below them is named on LIST and LOOKUP from its tables: `services/<name>`
  (pid endpoint classes) for name-table entries whose owner is alive -- the
  table keeps a dead owner's name -- named by a never-reused serial;
  `class/<class>/<instance>` a LINK to `../../services/<name>` by provider
  endpoint (`service_class_registry_class_at` / `_provider_at`); `proc/<pid>`
  (name state runtime memory ipc ring) from `process_stats_for_pid` /
  `process_next_reportable_pid`, the `ps` snapshot, zombies included.
  Tokens, escaping, entry packing and value text are `pm_sysfs_format.c`,
  host-tested (`test_pm_sysfs_format`).
  Validation: `tests/test_sysfs.py` (filesystem battery; the test-only owner
  `examples/c/sysfs_probe` registers `/sys/test`: render per open, links,
  listed directory, NODE_GONE, timeout, unregister, sweep on death, replay
  after a sysfs restart; `examples/c/dev_probe` checks the device nodes through
  `/dev`; device-manager's `devices/` after that restart, a virtio PCI vendor
  and a block size among its values; `mounts/` and `units/` after that
  restart, sysfs's own mount and unit agreeing on its pid and the unit reading
  test_8's kill, and a tmpfs mount and its unit appearing on mount and going on
  umount; `services/`, `class/` and `proc/` after that restart, a class
  instance's link read through, fs-manager's process values, and a killed
  service dropping out of `services/` while its name stays in the table; the
  probe's `test/echo` stream told its opener, a READ waiting until a write, a
  killed reader's close reaching the owner, and the owner's death failing a
  waiting READ; `/dev/tty` written to the writer's terminal, refused to a
  supervised unit, which has none, and a typed line reaching both a reader
  and the shell), `tests/unit/test_fs_sysfs_store.zig` (29 cases),
  `tests/unit/test_vt_ttydev.c`, `tests/unit/test_vt_ldisc.c` (the
  `committed` hook).
  Owner streams: an owner registers a `STREAM`, and sysfs forwards OPEN, READ,
  WRITE and CLOSE to it as `SYSFS_STREAM_*_REQ` with a
  `wasmos_sysfs_stream_request_t` in a buffer sysfs lends READ; READ and WRITE
  reborrow fs-manager's grant on the reader's buffer to the owner for the one
  request, and a READ has no deadline. fs-manager puts a
  `wasmos_fs_open_desc_t` (the client's context) after the path of every OPEN
  it forwards; sysfs believes it only from the `fs.vfs` holder (any sender
  reaches a backend's FS endpoint: #690).
  `tty`: vt registers `devices/char/tty` (capability `sysfs.register`) through
  the libsys owner helper, which serves streams with
  `wasmos_sys_sysfs_owner_serve_streams` and `wasmos_sys_sysfs_stream_answer`
  (a request may be answered later). An OPEN binds a descriptor to the
  opener's controlling slot (`console_ctty_of`), refused for opener 0 or ctty
  0 (`vt.NO_TTY_FOR_SOURCE`); a WRITE goes to the slot's output; the line
  discipline's `committed` hook copies every committed byte to each
  descriptor's own queue (`vt_ttydev.c`), and waiting READs are answered after
  the message that committed input. A closed pseudo slot reads end of file
  and refuses writes (`vt.TTY_HUNG_UP`).
  `tty/` (#1205): vt registers its slot table under `/sys/tty` (`visible`,
  `serial`, and per slot `kind cols rows mode shell`, no `cols rows` on the
  GUI slot, `owner` for a pseudo slot), rendered at read time by
  `src/services/vt/vt_sysfs.c`; a pseudo slot's directory is registered at
  `VT_PTY_OPEN_REQ` and unregistered on its close. Tests: `tests/unit/test_vt_sysfs.c`, `tests/test_sysfs.py`
  (`test_9g`, text slots), `tests/test_terminal.py` (a pseudo slot's
  directory, its shell and owner pids, gone after the session).
- MOUNTED AT `/`. `fs-manager` holds a mount as an absolute canonical PATH
  (`fs_backend_t.mount_path`, 64 bytes) and routes a request to the longest such
  path prefixing it on a whole-segment boundary, so `/` is the owner of last
  resort, `/wfs` does not own `/wfsx`, and a mount at `/mnt/usb` outranks `/mnt`
  without a special case. A mount POINT is a directory `fs-manager` creates in the
  filesystem covering it (`fsmgr_ensure_mount_points`, ancestors included), which
  is what retired `send_virtual_root_listing`: `ls /` is an ordinary forwarded
  readdir whose entries the root filesystem actually holds. `cd /` on a system
  with nothing mounted at `/` still succeeds and lists nothing. Pinned end to end
  by `tests/test_vfs_root_mount.py` (filesystem battery, 17 cases). A
  `SUBSYSTEM=="boot"` rule carries `ENV{MOUNT}` now, delivered as a `mount=`
  startup argument, which places a filesystem that has no backing device: two
  tmpfs instances sit at `/home/user` (a mount at depth, ancestors created in the
  root filesystem) and `/wfs/nested` (a mount inside a mount, point created in the
  WFS volume, shadowing the file the volume holds there). Neither needs a disk.
  `src/utils/mkdir/` is
  the CLI tool that exercises it: `mkdir [-p] <dir>...`, where `-p` creates every
  missing ancestor and treats an existing directory as success. A second tmpfs instance
  is still not spawnable from a rule file: `SUBSYSTEM=="boot"` rules parse only
  `SUBSYSTEM` and `RUN`, so they cannot carry `ENV{MOUNT}`.
- A backend reports its filesystem as `FS_TYPE_*` in `FSMGR_IPC_BACKEND_INFO_RESP`
  `arg1`, separately from `kind`; initfs reports `FS_TYPE_INITFS`, so a
  pseudo-filesystem is a value in that enum and sysfs (proposed,
  `architecture/40-sysfs.md`, #639) needs no branch where a mount is named. `kind` only separates block-backed from initfs,
  so every block-backed backend shares one value; `mount` previously named the
  filesystem from it and reported both WFS volumes as `fs-fat`. The root
  filesystem is likewise selected by its mount PATH rather than by position in the
  registration table, which had made it a function of registration order
  (`fs_manager_backends.c`, `tests/unit/test_fs_manager_backends.c`).
- The working directory is a full canonical VFS path owned by `fs-manager`: every
  client path is joined onto it before routing, a spawned process inherits its
  spawner's path by copy, and `FS_IPC_CHDIR` reports the resolved path back so no
  client keeps a second copy. Routing then acts on an absolute path only, and a
  path that no mount prefixes (longest prefix on a segment boundary) is NOT SERVED: the caller reports
  `WASMOS_ERR_FS_NOT_FOUND`. There is deliberately no fallback backend — the one
  that passed such a path to the boot volume made `/system/utils/ip` a second
  name for `/boot/system/utils/ip` that appeared in no listing.
- `FS_IPC_CHDIR` carries its target as a path in a transfer buffer, so `cd` takes
  one request at any depth and reaches directory names up to a backend's own
  maximum (255 bytes for WFS) instead of the 15 that fit in the argument words.
  optional `/user`. `/user` is a raw GPT image built by
  `scripts/make_gpt_image.py` from the contents of `userfs/` -- one FAT16
  partition labelled `user`, mounted by a rule that names that label and nothing
  else. `/boot` remains a vvfat MBR disk mounted by a whole-disk rule, because
  the firmware boots it and the partition manager cannot run before it.
- `fs-fat` is a single-threaded, non-blocking reactor: queued operation
  contexts are resumable stackless coroutines, while one active operation uses
  the shared 8 KiB block/DMA buffer. It supports FAT12/16/32 and LFN, reports
  `FS_ERR_*`, and binds to the block device named by the `id=` in its startup
  arguments. `mount=` in those arguments is where the volume goes; the descriptor
  says whether the device is a partition, and therefore whether its first sector
  is a boot sector or may be a partition table.
- A file read lands whole sectors in the client's buffer in runs that cross
  cluster boundaries wherever the chain continues on disk (the next cluster is
  the current one + 1), up to `WASMOS_BLOCK_ZC_MAX_SECTORS` per block request;
  only a jump in the chain, the cap or a partial sector ends a run (#512).
  Baseline: the 32 MB SoundFont on the test ESP reads in ~0.45-0.7 s on
  aarch64 HVF (~1.9 s with one request per cluster).
  `tests/unit/test_fat_read.c` pins the request count over contiguous,
  fragmented and capped files, short transfers and partial sectors.
- Long file names are UTF-8 at the API and UTF-16 on disk, in both directions.
  Reading gathers UTF-16 units positionally (LFN entries arrive highest-ordinal
  first, each carrying a fixed slice, which variable-length UTF-8 cannot do) and
  converts once at the end; creating decodes the name to UTF-16 and sizes the
  entry chain by UNIT count, not byte count. Malformed UTF-8, overlong
  encodings and unpaired surrogates are refused rather than stored. A name whose
  UTF-8 form exceeds the accumulator falls back to the entry's 8.3 short name —
  a name that can be opened — rather than being truncated.
- Every READ-side directory scan walks the whole cluster chain: lookup,
  short-name collision, the emptiness check `rmdir` depends on, the readdir
  stream, and `chdir` — which reached that by delegating to `fat_find_in_dir`
  instead of carrying a second scan of its own, deleting more code than it
  added. Each is bounded by the volume's cluster count, so a corrupt cyclic
  chain fails `WASMOS_ERR_FS_CORRUPT` rather than hanging the reactor — an entry
  budget is deliberately not what terminates the walk.
- FAT32 is served on the read path, not merely detected: 28-bit FAT entries
  (the reserved top nibble is preserved on write, never treated as part of a
  cluster number), the start cluster split across dirent bytes 26..27 and
  20..21, and a ROOT that is an ordinary cluster chain rather than a fixed
  region. `fat_root_origin` is the single place that knows which of those two a
  volume has, so resolve, readdir and chdir no longer open-code it. Cluster
  numbers are `uint32_t` throughout; a 16-bit field would have silently
  addressed the wrong sector rather than erroring. Directory-level mutation is
  covered too (create, mkdir, rmdir, chain append); file DATA read/write on
  FAT32 is not, because it runs through the client transfer-buffer path.
- FAT interop is checked against real tools, not only against this repository's
  own reading of the format. `ninja -C out/<dir> run-fat-image-tests`
  formats FAT16, FAT16+LFN and FAT32 volumes with the platform's own
  `mkfs.vfat`/`newfs_msdos`, has the driver mount, read and MODIFY each, then
  runs `fsck.vfat`/`fsck_msdos` over the result and mounts it on the host to
  confirm the entries the driver created are visible to the operating system.
  It skips when no formatter is installed, so it is a separate target rather
  than part of `run-kernel-unit-tests`.

  The mutations are: a new empty file; a new file with content; a file spanning
  several clusters; an OVERWRITE of a file the formatter wrote, shrinking it; a
  new directory with a file inside it; and an unlink of one of the formatter's
  files. The host then compares CONTENT byte for byte — including the
  multi-cluster file against a position-dependent pattern, so a shifted or
  truncated copy fails — and confirms the unlinked file is gone while untouched
  files still read correctly.

  Judge that target by its output, not its exit status: `fsck -n` reports a
  fault and still exits 0, so the script greps the report. Two real defects came
  out of its first run — a `..` entry written with a non-zero start cluster
  under a FAT12/16 root, and FSInfo free-space drift. Both are fixed: the FSInfo free count is kept in
  step on every allocation change (`fat_alloc.c`).

  Writes go through `fat_op_write` itself. That entry point used to be
  unreachable from a 64-bit host because it passes the client buffer's address
  to `wasmos_xfer_buffer_read`, and while that parameter was declared `int32_t`
  a host pointer did not survive it. The `dst`/`src` params now carry a
  `c_type` of `void*`/`const void*` in `abi/hostcalls.yaml`, which changes no
  wire format — a pointer is 32 bits on wasm32, so the import is still an i32 —
  and makes the same code host-drivable. Prefer that over `addr_cast(int32_t,
  …)` for any new buffer-address parameter.

  Opens go through `fat_op_open`, so the `O_CREAT`/`O_TRUNC`/`O_APPEND`
  handling runs — a slot built by hand skips it entirely. The truncating case
  is checked as a real shrink: a 64-byte file reopened with `O_TRUNC` and
  rewritten with 19 bytes must be 19 bytes on the host, not 19 new bytes in
  front of 45 stale ones. Note `O_TRUNC` resets the size without freeing the
  cluster chain, so a truncated file keeps its capacity; `fsck` accepts that.

  Rename is exercised too — a rename within a directory and a move into another
  — with the host confirming the content arrives under the new name and the old
  path is gone.

  Reads go through `fat_op_read` itself, including its zero-copy whole-sector
  passthrough and the bounce-through-the-staging-sector path a partial sector
  takes: the harness models the borrow passthrough by treating the image as the
  block server and its transfer buffer as the client's, which is the same shape
  from the driver's side. File data therefore round-trips on FAT32 as well as
  FAT16.
- The write side addresses directory slots CHAIN-RELATIVELY. An entry index
  counts across the whole directory and is resolved to a physical sector by
  `fat_dir_entry_locate`, which walks the chain; `dir_lba + index /
  entries_per_sector` was valid only inside one contiguous run. That is what
  lets a create or rename use a free slot in any cluster, lets a run of free
  slots straddle a cluster boundary, and lets the LFN back-walk in
  `fat_delete_dir_entry_chain` cross back into the previous cluster.
  `fat_dir_entry_info_t` therefore carries both forms: the physical triple the
  open-file table records, and the chain-relative index the writer and deleter
  address.
- Directories GROW. When every cluster is full, `fat_find_free_dir_slots`
  allocates a cluster, marks it end-of-chain, zeroes it and only then links it
  on — so an interruption leaves an unreferenced cluster rather than a directory
  whose last cluster holds garbage.
- `ls` orders its listing; the filesystem does not. The backend streams entries
  in on-disk slot order, which is not even insertion order — a freed slot is
  reused, so a file created after a deletion appears in the hole. FAT specifies
  no ordering and POSIX `readdir()` guarantees none, and the backend emits
  entries as it walks the cluster chain, so sorting there would mean buffering a
  whole directory before the first byte. The CLI collects and sorts instead
  (`src/services/cli/cli_ls_order.c`, split out for unit testing like
  `fs_manager_path.c`): case-insensitive, with digit runs compared by value so
  `f9` precedes `f10`, and a trailing `/` treated as the directory marker rather
  than part of the name.

  The collector is bounded (192 entries / 4 KiB of names). A directory past that
  is printed IN FULL in on-disk order with a visible note, never truncated and
  never half-sorted — an omitted file is worse than an awkward order. `cat`
  still streams straight through; a file's bytes are never buffered or
  reordered.
- Rename/move exists end to end: libc `rename()` -> `FS_IPC_RENAME_REQ` (both
  paths in one transfer buffer, source at offset 0 and destination after its
  NUL) -> fs-manager routing -> `fat_rename_path`. Only the directory entry
  moves; the cluster chain is never read or copied, so a rename costs the same
  regardless of file size. The new entry is written BEFORE the old is
  tombstoned, so an interruption leaves the chain reachable under two names
  rather than none. A directory that changes parents has its `..` rewritten
  under the same 0-when-parent-is-root rule `mkdir` uses.

  An existing destination FILE is replaced, as POSIX requires: the destination's
  entry is pointed at the source's data, the source name is dropped, and only
  then is the replaced chain released — so an interruption leaves an orphaned
  chain rather than a lost file. Replacing a DIRECTORY is refused, because
  freeing its contents would be a recursive delete wearing a rename's clothes.
  The driver-level entry point still defaults to refusing; `replace` is opt-in
  there and set by the IPC path, so a mistyped internal call cannot destroy
  data. An open source or destination is refused (`WASMOS_ERR_FS_BUSY`) because
  a descriptor records where its directory entry lives, and cross-mount renames
  are refused by fs-manager.
- fs-wfs reads straight into the client's transfer buffer: a READ resolves the
  object record once, and each run of whole blocks contiguous on disk is one
  `BLOCK_DST_XFER_BUFFER` request of up to 64 KiB, written by the block server
  through fs-manager's grant re-lent for the READ (`wfs_block_direct_arm`).
  Partial blocks, redirected reads, an ungranted client and a refused
  destination stage one block at a time. Before, every 4 KiB cost two block
  round trips; Doom's start-up on aarch64 HVF went from 20-49 s to 5-8 s
  (host under load) to its first frame. `tests/unit/test_wfs_read_direct.c`
  pins the request count, short transfers, the restart re-lend and the
  refusal fallback.
- Block transfers move at most 128 sectors (64 KiB) to or from a transfer
  buffer (`WASMOS_BLOCK_ZC_MAX_SECTORS`). virtio-blk accepts
  `VIRTIO_BLK_F_SIZE_MAX` and moves at most `size_max` per request, reporting the
  count; virtio-blk and ata declare a 16-page `dma.buffer` budget, which bounds
  one mapping.
- Block destinations carry authority (#839, #842). A block request names only a
  transfer buffer the sender lent (`BLOCK_DST_XFER_BUFFER`); the retired
  physical-address kind is refused with `block_dev.DESTINATION_KIND`, and every
  server (virtio-blk, ata, the partition proxy) acts with the borrow
  `xfer_buffer_lent_borrow` resolves for the sender, else `block_dev.NOT_LENT`.
  virtio-blk stages a grant it cannot map for DMA through a 16 KiB region it
  owns; ata falls back to PIO. `block_buffer_copy`/`block_buffer_write` act only
  on the caller's own block buffer (`block.NOT_OWNER` otherwise) on both
  runtimes. fs-fat, fs-wfs, mkfs.wfs, fsck.wfs, blkinfo and the partition and
  volume managers stage through transfer buffers they own.
  `tests/test_block_buffer_authority.py` (probe `examples/c/block_dma_probe`)
  pins both refusals against a live victim process.
- WFS, the repository's own on-disk filesystem
  (`docs/WFS_WASMOS_FILE_SYSTEM.md`), has the whole of the spec's PHASE 1 (§23)
  IMPLEMENTED: superblock and byte-offset mount, block-group descriptors, the object
  table, directories, extents and the extent tree, seeded checksums,
  feature-flag validation, and a read-only mount. Inline data works too, ahead
  of the order that defers it to phase 4. `src/drivers/fs/wfs` runs every
  operation as a task on the SYSTEM coroutine runtime; `mkfs_wfs` is the host
  formatter and `--populate` places a host tree into an image. A volume is
  mounted in the guest at `/wfs` from ATA unit 2 by a device-manager rule, and
  `tests/test_wfs_mount_read.py` exercises it end to end.
- A damaged primary superblock no longer fails the WFS mount: the backup scan
  (§5) reads the odd groups' first blocks and takes the valid copy with the
  highest `generation`. `block_size` is exactly the field an unreadable primary
  does not supply, so each candidate is tried at all three permitted sizes —
  bounded, because `blocks_per_group` follows from `block_size` rather than
  being stored freely. A wrong guess is self-rejecting: a backup is sealed under
  its own block number in the volume's block units, so a wrong size implies a
  wrong checksum seed. The scan reaches four backup-bearing groups; beyond that
  is an fsck case, not a reason to read the whole device. When nothing
  validates, the mount reports the PRIMARY's failure, since a scan-shaped error
  would send a reader looking for a backup the geometry may never have had.
- A volume mounted from a backup is READ-ONLY. The primary is still damaged and
  the adopted copy's generation may trail it, so writing under it would compound
  the damage; fsck (§24) is what rebuilds the primary. This is a policy the
  format does not mandate, and it costs nothing while phase 1 is read-only
  anyway — it exists so the phase-2 write path cannot silently trust a recovered
  superblock.
- WFS block ALLOCATION exists (phase 2's first item): `wfs_bitmap.c` holds the
  bit access and the run search, `wfs_alloc.c` the task that marks a run and
  accounts for it. The bitmaps are authoritative and the free counters are
  derived from them, so the bitmap is written FIRST — a crash between the two
  leaves a stale counter, which fsck rebuilds, whereas the reverse order would
  leave a counter recording an allocation the bitmap does not, and the next
  allocator would hand the same blocks to a second object.
  Policy follows §12: prefer the group holding the parent, take a contiguous run
  where one exists, fall back to a shorter run (the caller returns for the
  remainder), fall back to another group. A derived counter is never trusted to
  EXCLUDE a group, because a stale one would lose real free space; the bitmap is
  always read. Group bits are clamped to the device, so the allocator does not
  depend on the formatter having marked the past-the-end bits of a partial final
  group.
  A write is refused on `super.read_only` rather than on either of its causes (a
  replay owed, or a primary recovered from a backup), which is what keeps a
  backup-mounted volume from becoming writable by omission; it is refused before
  any block is touched.
- A volume says `WFS_STATE_DIRTY` on disk before any metadata write lands
  (`wfs_sync.c`, marked once per mount and driven by the allocator). That flag is
  the whole of WFS's crash safety until the journal exists: `wfs_mount_task` turns
  a non-clean state into `needs_replay` and mounts read-only, so a crash
  mid-allocation leaves a volume that refuses writes rather than one serving a
  bitmap and a counter that disagree. The superblock is RESEALED, not merely
  patched — its checksum covers `state`, and a volume that no longer validates
  reads as corrupt, which is worse than one that reads as dirty. Marking is
  refused on a read-only volume, which would otherwise look like an interrupted
  write it never had.
- `wfs_block_write_begin` stages the block into the server's buffer before
  submitting, which it previously did not — a write persisted whatever that
  buffer held. A staging failure sends no request and is reported at the take, so
  a NULL future cannot pass for the cache-hit case and let a write that never
  happened read back as success.
- WFS FILE WRITES exist (`wfs_write.c`): overwrite inside allocated blocks,
  writes straddling a block boundary, appends that allocate and extend the extent
  map, and in-place patching of an object stored inline. Update order is data
  blocks THEN the object record — the record names the data, so a crash before it
  leaves blocks allocated but unreferenced (space fsck reclaims), whereas a record
  written first would name blocks still holding what they held before. A freshly
  allocated block is never read: it holds pre-allocation content, so a partial
  write zeroes it and patches, which is what makes an unwritten range read as
  zeroes. Blocks are allocated ONE at a time, because a longer run would have to
  be recorded before it is written. A new run continuing the last one both
  logically and physically extends that extent rather than adding one, so an
  appended file stays at a single extent.
  Two growth cases are refused rather than half-done, each with a TODO at the
  site: an inline object outgrowing `WFS_INLINE_DATA_MAX` (promotion must read the
  inline bytes before an extent is written over them), and an object needing more
  than `WFS_INLINE_EXTENTS` extents (the tree reader exists, the writer does not).
- WFS TRUNCATION exists (`wfs_truncate.c`). Blocks can
  now be released as well as taken: `wfs_free_blocks_task` clears bitmap bits and
  credits the derived counters, handling a run that spans groups as two passes
  because that is two bitmaps and two counters.
  The crash-safety order REVERSES relative to a write, on one principle. A write
  is data then record; a truncation is record then free. Both pick the order whose
  crash leaves a LEAK -- blocks allocated but unreferenced, which fsck reclaims --
  never a block the record still names after the bitmap released it, which a later
  allocation would hand to a second object.
  GROWING allocates nothing: the new range is a hole and reads as zeroes (§9), so
  a grown file is sparse until something writes into it. SHRINKING zeroes the tail
  of the block the new end falls inside, because that block stays allocated and
  those bytes are what a later grow would read; the same applies to an inline
  object, whose record keeps its 144 bytes whatever the size says. This is
  deliberately unlike `fs-fat`, where `O_TRUNC` resets the size without freeing
  the chain and a truncated file keeps its capacity.
  Each step of the tree trim judges the free task's own join result (#1120);
  `test_wfs_truncate` builds with pattern-initialized locals, so a step that
  reads a local only an earlier step set fails there.
- WFS writes are reachable from a guest: `FS_IPC_WRITE_REQ` is served, `OPEN`
  accepts write modes, `O_TRUNC` truncates BEFORE the fd is handed out (so the fd
  latches the truncated size) and `O_APPEND` starts the cursor at the end. An fd
  remembers its access mode, so a write through a read-only descriptor is
  `WASMOS_ERR_FS_ACCESS` — an fd-mode violation, distinct from a read-only VOLUME
  and from a full one. The handler re-reads the object record per chunk, which is
  load-bearing rather than symmetric with the read path: a write mutates the
  extent map, and a chunk starting from a stale copy would allocate against the
  pre-write map and lose the previous chunk's extent. A partial write reports what
  landed alongside the error, since a client resending from zero would duplicate
  bytes already on disk.
  `O_CREAT` is refused rather than satisfied by an existing file of that name, as
  are `UNLINK`/`MKDIR`/`RMDIR`/`RENAME`: all of them need a directory-record
  writer, which phase 2 did not build.
  `examples/c/wfs_write_smoke` covers the layer no host suite can link — the
  driver's IPC dispatch — going through plain libc for an inline file, a write
  straddling a block boundary, a read-only fd, and the `O_CREAT` refusal.
- WFS has a NAMESPACE writer: create, mkdir, unlink, rmdir and rename, over object
  allocation and per-block record surgery. Directories GROW — an insert with no
  room allocates a block, lays it out, and appends it to the extent map, extending
  the last extent when the new block continues it so a directory that grew
  repeatedly stays at one extent rather than burning the six inline slots.
  Order everywhere is whichever sequence leaves a LEAK when interrupted: create
  writes the object before the directory record; unlink and rmdir take the record
  off disk before freeing anything; rename INSERTS before removing, so an
  interruption leaves the object reachable under both names rather than neither.
  A leak is space fsck reclaims; the alternative is an entry naming an id that is
  unallocated or reused, which no later pass can repair.
  rmdir refuses a non-empty directory (`.` and `..` are not contents), rename does
  not replace an existing name, and deletion frees an object's extents DIRECTLY
  rather than through truncate — truncate refuses a directory on purpose, and that
  guarantee is not relaxed for an internal caller.
  `tests/unit/test_wfs_namespace.c` verifies the whole image after each mutation:
  every directory chain validates, every tail checksum matches, and every entry
  names a record that verifies. That is what makes its failure cases mean
  something — an assertion that an error code came back would also pass with a
  half-written directory on disk.
- WFS phase accounting, stated against the bar that matters: a phase is not done
  until it works END TO END IN THE OS, not when its host suites pass. By that bar
  NEITHER phase 1 nor phase 2 is complete, and the earlier claim that phase 2 was
  finished was wrong.
  Reachable from a guest today: mount, readdir, chdir (including deep paths and
  names past 15 bytes), reads (inline, multi-block, relative and absolute), and
  writes that patch an inline file or overwrite existing blocks across a boundary
  (`examples/c/wfs_write_smoke`).
  NOT reachable or not exercised in the OS, though implemented and host-tested:
  block allocation (nothing in the guest appends past EOF, so no write has ever
  allocated); truncation (`O_TRUNC` is wired but no guest exercises it); the whole
  namespace writer (`MKDIR`/`UNLINK`/`RMDIR`/`RENAME` still answer UNSUPPORTED in
  `fs_wfs.c`'s dispatch and `O_CREAT` is refused); and the extent TREE reader,
  because mkfs_wfs bump-allocates contiguous runs so every file it writes has a
  single extent and no volume in the guest has a tree to walk.
  Two format capabilities are missing outright, each refused explicitly with a
  TODO at the site rather than half-done: the extent-tree WRITER, so an object
  caps at `WFS_INLINE_EXTENTS` extents, and inline-to-extent promotion, so a file
  stored inline cannot grow past `WFS_INLINE_DATA_MAX`.
- Still deferred in WFS: a sync path that writes the superblock back, so on-disk
  `free_blocks` trails the bitmaps until then. (The extent-tree writer, inline-to-
  extent promotion and journal replay have since landed; see the phase-3 entries
  at the end of this section.)
- `block_buffer_map` overlays a caller block buffer into linear memory so FAT
  I/O normally avoids staging copies. Bounds checks limit legacy copy/write
  calls to the live block slot.
- Current limitations: ATA remains PIO-only; `fs-init` has not yet adopted the
  reactor model; initfs whole-blob mapping is still copy-based.

## Services and System Startup

- **A restarted console shell finds its restarted vt** (#486). Service names
  are never removed, so a console shell restarted after its vt's hangup can
  look up "vt" while the name still names the killed vt's dead endpoint. The
  shell follows "vt" with a watch rather than a one-shot await; when its writer
  registration's send fails `WASMOS_NOENT` it forgets that binding and waits
  for the watch to report the successor's, then registers there, falling back
  to serial only at its 30 s deadline. `test_vt_restart_shell_input` holds the vt's registration with
  `debug.vt_register_delay_ms`, which makes the stale window certain.

- The process and thread tables have no fixed size (#183, #272). Both are
  `ktable_t`s: they grow a chunk at a time (32 processes, 64 threads) when every
  slot is taken, and never move or free a slot, so the lock-free pid lookup in
  the dispatch path and the per-CPU cached `process_t*`/`thread_t*` stay valid.
  `process.TABLE_FULL` and `process.THREAD_TABLE_FULL` now mean no memory was
  left to grow the table, and `process_find_slot` logs that once per episode.
  The per-process side tables (IPC last-message, block and FS-peer slots,
  overlay and DMA-region windows, IPC_CALL reply slots, native-driver image
  accounting) are chunked `list_t`s that grow on use.
- Startup order is `init` -> `fs-manager` -> `fs-tmpfs` -> `fs-init` ->
  `device-manager` -> `sysinit`. Readiness gating prevents dependent boot steps
  from racing ahead. `fs-tmpfs` precedes `fs-init` and `device-manager` because a
  mount point is a directory in the root filesystem, so the root has to be
  mounted before anything mounts onto it.
- `device-manager` consumes PCI/ACPI inventory and bootstrap/runtime rules,
  spawning drivers with matched capabilities and optional startup identity: a
  PCI match gets `pci=`/`io=`/`irq=` args, an ACPI match `hid=`, `io=` or
  `mmio=`, `irq=` and `console=1` for the firmware's console. Bus services
  publish descriptors (`DEVMGR_PUBLISH_DEVICE_DESC`,
  `DEVMGR_PUBLISH_ACPI_DEVICE_DESC`); the packed `DEVMGR_PUBLISH_DEVICE` is
  retired. An ACPI device carries its `_CRS` register windows, each granted as
  a region in firmware order, so the i8042 keyboard gets ports 0x60 and 0x64
  and nothing between them. A matched
  device whose driver never becomes ready within its retries is given up on and
  logged, so the one-at-a-time spawn queue moves on to the next rule.
- The UART drivers are one chip-independent core (`src/drivers/tty/serial/
  serial_core.ts`: "sin" registration, the vt subscription, the RX ring, IRQ
  and polling) linked with one chip backend per image: `uart16550.wap`
  (`io.port`) and `pl011.wap` (`mmio.map`), so neither holds the other's
  capability. A driver reaches its UART only through its region grant
  (`io_region_*`); the console instance ("sin") is the one spawned with
  `console=1`, or COM1 when the firmware names none. The shipped x86_64 rule
  binds COM1 only; the aarch64 rule matches `ATTR{hid}=="ARMH0011"`.
- `chardev` is a normal initfs WASM driver started by a boot rule and registered
  through the service registry; it is no longer kernel-embedded.
- `sysinit` drives `.rc` workflows, environment scopes, `script`/`source`, and
  starts the compositor-dependent graphical apps before the CLI when enabled.
- Native services use explicit cancellation for stack-backed synchronous IPC
  waits. `font-service` provides TTF measurement/rasterization for compositor
  and libui clients.
- The `vt` service is the I/O multiplexer (`docs/architecture/19`), phases 0–5
  shipped: serial RX via IRQ4 into the serial-bound slot, push-based CLI input, a
  single loadable-keymap decoder, a default-visible system console (vt-1), the
  serial-bound selector (`tty -s N`), lazy per-slot shells, and tty switches that
  repaint with one shared-buffer grid blit. The compositor owns the framebuffer
  only while vt-0 is visible (`VT_IPC_VIS_NOTIFY`). It answers a hide with
  `VT_IPC_VIS_RELEASED`, and the vt repaints its text slot over any frame the
  compositor composed before the notify arrived (#503).
- Console output is routed by slot. Every process has a controlling slot
  (`process_t.ctty`): a shell gets the slot it was spawned for, anything else
  inherits its requester's, and services/drivers have none. `wasmos_console_write`
  and native `api->console_write` publish into the vt's console ring (a VT-owned
  SPSC ring on a `BUFFER_KIND_TRANSFER` xfer-buffer, 16 KiB, with a
  `VT_IPC_KLOG_NOTIFY` doorbell) as records tagged with that slot; kernel log is
  slot 0 and is shown on vt-1. Registering the ring hands COM1 to the vt, which
  transmits only the serial-bound slot's stream (`serial_owner_write`); the kernel
  transmits directly only before the ring exists, kernel log a full ring cannot
  take, and on the unlocked panic path. A guest writing to its own slot waits
  while the ring is full (`console_write_slot`, woken by the vt's
  `wasmos_console_ring_consumed` every 4 KiB of a drain), so its output arrives
  whole and in order; it falls back to COM1 only when the vt has consumed nothing
  for a second. Regression-tested by `tests/test_console_flood.py` (2000 lines,
  several rings' worth). Per slot, `vt_outmux` merges writer output with the
  kernel log so a log line never lands inside a typed command (it erases the open
  line, prints, and repaints it). `VT_IPC_WRITE_REQ` is retired.
- Keyboard input is Unicode end to end. The vt decodes set-1 scancodes
  (0x00-0x7F, the ISO key 0x56 included) through a four-level layout (plain,
  Shift, AltGr, Shift+AltGr) of code points (`vt_keymap.c`), hands programs
  UTF-8 and forwards the full code point to the compositor, whose
  `GFX_EVENT_KEY` carries it in arg1 beside the flags (arg2) and the scancode
  (arg3, `gfx_event_record_t` grown to 20 bytes, `GFX_IPC_ABI_VERSION` 2);
  libui hands key handlers the code point and scancode in one key code
  (`ui_key_char`/`ui_key_scancode`), and the graphical terminal sends the
  character as UTF-8. Ctrl+letter follows the layout's plain layer (Ctrl+W
  reaches programs; Ctrl+Z stays on Z in QWERTZ). Line editing -- the vt's canonical line discipline and the shell's
  own editor (`cli_line.c`) -- is UTF-8: Backspace, Ctrl+W, Ctrl+U and a
  history recall erase whole characters over the columns they took, a tab's
  recomputed from the line's start column as n_tty does (`src/shared/termline.c`;
  #1227-#1230). The text console draws 8x16 faces derived from Terminus Font
  (regular and bold, 1356 code points, a box for any other;
  `font_console16.h`, generated by `scripts/gen_console_font.py`, the OFL text
  installed as `system/licenses/OFL-console-font.txt`; #1231), so typed and printed non-ASCII text
  shows; `tests/test_unicode_keyboard.py` types `öäüß€<>|` on a German layout
  into a text slot and the graphical terminal.
- Keyboard layouts (#1232; doc 19, "Keyboard Layouts"). Every layout and
  variant of xkeyboard-config 2.48's evdev rules is generated and checked in
  (597 `.kmap` files, about 1.9 MiB; only `custom` is skipped) by
  `scripts/gen_keymaps.py`, which also writes the Kconfig "Keyboard layouts"
  menu: a switch per layout (`us` on), its variants under it, and the
  "Default keyboard layout" choice. Only switched-on layouts are installed
  under `/wasmos/system/keymaps`. At boot the vt reads `/wasmos/etc/keyboard`
  (`layout <name>`) and falls back to the build's default for a missing,
  unparseable or not-installed choice, to the built-in US layout for a
  malformed file. `VT_IPC_SET_KEYMAP_REQ` (descriptor in a client-owned
  transfer buffer, deferred reply, capability `keymap.set`) switches at run
  time, keeping held modifiers and releasing held keys with the character
  they typed; `/sys/tty/keymap` names the active layout. The `keymap`
  utility shows (`keymap`), lists (`keymap list`) and switches (`keymap set
  <name> [--save]`, `--save` writing the boot configuration);
  `tests/test_keymap.py` switches, types German keys, and boots again with
  the saved layout.
- Every vt text slot's output is interpreted by a libterm terminal
  (`libterm.wlp`: libtsm v4.3.0 from `libs/libtsm`, unmodified, plus the glue
  in `src/libterm`; doc 19, "Escape Sequence Parser"), which holds the screen
  and the cursor (#834 step 1). The vt is a `-pie` module (`-lterm`,
  `max_memory` 32 MiB; at most `VT_PTY_SLOTS_MAX` pseudo slots, 4 per
  master). Output is fed with ONLCR; the ldisc echoes erases as `\b \b`
  (pending-wrap case #1199); the visible slot is drawn and blitted whole once
  per output batch (`FBTEXT_IPC_SCROLL_REQ` unused). Cells are 16 bytes
  (`wasmos/term_cell.h`; doc 20, "Cell Rendering", #1193): tagged colour words
  -- default, base-16 palette in ANSI order, direct RGB -- with 256-colour
  indices 16..255 resolved to xterm's RGB in libterm, and attribute bits that
  both renderers draw (bold as the bright palette colour, dim, underline,
  strike, inverse; blink steady; faces per glyph style with a regular
  fallback, regular only so far). Dim and strike are not set yet: libtsm drops
  SGR 2 and 9 (#1218). `FBTEXT_IPC_CELL_WRITE_REQ` is retired; a slot switch
  repaints through the grid blit, and a blit that cannot be sent is owed to
  the loop's next wake, which nothing schedules (#1220). The vt attaches its
  grid once per framebuffer bind, after the geometry query, and logs a
  refused attach; the FBTEXT server holds one grid mapping, unmapping a
  superseded one and the grid of a vt that hung up. Raw-mode keys are encoded by the terminal (DECCKM, xterm
  modifiers); device-attribute and cursor-position queries are answered into
  the slot's input. Host suites: `tests/unit/test_libterm.c` (plain and
  ASan/UBSan), `test_libterm_nomem.c`, `test_vt_slots.c`, `test_vt_outmux.c`,
  `test_vt_ldisc.c`. `libterm.zig` binds it for Zig
  (`tests/unit/test_libterm_zig.zig`); Rust, Go and AssemblyScript bindings
  are open (#1207).
- A pseudo slot is a byte stream (#834 step 2; doc 19, "Pseudo Slots"): the
  vt keeps its line discipline and writes its output, with ONLCR, into a byte
  ring the master owns and lends READ|WRITE (`VT_PTY_STREAM_REQ`), ringing a
  notification endpoint the master granted it; the master rings the vt's
  endpoint when a read finds the vt waiting for room. What does not fit waits
  in a per-slot backlog of up to 256 KiB; past it output is dropped and
  reported once in the stream (`[vt: <n> bytes of output dropped]`); stalling
  the writer instead is #1206. One ring serves one stream, its buffer holds
  the ring and no more than the rest of its last page, and the doorbell is a
  notification endpoint the master owns; the vt grants its own endpoint only
  to a master whose stream it attached. The window size is a slot property: the master
  sets it (`VT_PTY_WINSIZE_REQ`), any process reads its controlling slot's
  (`VT_IPC_GET_WINSIZE_REQ`); no resize notification (#425). The grid
  protocol (`VT_PTY_ATTACH_REQ`, `VT_PTY_FETCH_REQ`, `VT_PTY_DIRTY`) is
  retired. Tests: `tests/test_pty_stream.py` (128 KiB through a 1 KiB ring
  drained at 128 bytes a millisecond: every line once, in order, no drop
  report, the ring found full on about a thousand reads; a 0-column window
  refused, the size the master set read back on the slot; streams refused
  for a ring in a larger buffer, the vt's own endpoint as doorbell and a
  second slot naming the first slot's ring, which then closes) and
  `tests/unit/test_vt_slots.c` (stream attach and refusals, a 200 KiB burst
  through a 1 KiB ring, the backlog's drop report in the program's bytes,
  unmapping, one ring per stream, the doorbell's owner, the ring buffer's
  bound, window-size bounds).
- The wasm libc heap (`src/libc/src/stdlib.c`) keeps blocks in address order
  with a separate free list: `malloc` is first fit over free blocks only,
  `free` merges with both neighbours in constant time and ignores a repeated
  free, `realloc` grows into a free neighbour in place; a refused
  `memory.grow` leaves a window above the heap outside it (#1203)
  (`tests/unit/test_libc_heap.c`, plain and ASan).
- A WARP ring-3 linear-memory extension request covers the whole 4 KiB page
  the faulting access needs (`warp_r3_linmem_request_len`,
  `src/kernel/include/warp_ring3.h`; #1198), not just the bytes it touches.
- The bootloader passes `\kernel.cmdline` from the ESP (optional, 255 bytes,
  `boot_info_t.cmdline`, `BOOT_INFO_VERSION` 6); the kernel publishes its
  `key=value` tokens into kenv first thing in `kmain`. The shipped file sets
  `log.serial=com2`: COM2 carries the kernel log only, written by the kernel
  directly (kmsg replay, then every kernel-log write, unlocked paths
  included). The QEMU harness captures COM2 per session and prints its tail on
  every timeout; the run targets write it to `<build-dir>/syslog.log`.
- The kernel log ring (kmsg, 64 KiB, `src/kernel/kmsg.c`) holds kernel log
  only, LF line ends, with a 64-bit byte sequence number that never wraps. The
  `kmsg_read` host call pages it by sequence number and reports overwritten
  bytes; the `dmesg` utility (`/boot/system/utils/dmesg.wap`) prints it. A fresh
  boot fits whole (about 15 KiB on the default config).
- The `logger` service appends the kernel log to `/var/log/messages` on the
  tmpfs root (lost at reboot), from the oldest ring byte on. It sleeps until the
  kernel wakes it: `kmsg_subscribe` registers an endpoint (4 subscriber slots,
  one per process) and `kmsg_poll` in the scheduler loop sends
  `WASMOS_IPC_KMSG_NOTIFY` once per batch of appends. All of its FS traffic and
  its ready notification are futures. The file is truncated at 1 MiB; there is
  no `messages.1` (the async FS client has no rename).
- WARP notes for the vt: its ring and blit overlays need `INITIAL_MEMORY` /
  `heap_pages` tuned so each window lands in declared linear memory below the
  2 MiB low-guard. A `--initial/max-memory` change changes the module's bytes
  and so its `.cache/warp_aot` key (`scripts/warp_aot_cached.py`).

## Drivers and Hardware

- **ACPI enumeration evaluates the namespace** (#474). acpi-bus loads the DSDT
  and every SSDT with uACPI (`libs/uacpi`, vendored unmodified at c0edecef62bc,
  built with `UACPI_REDUCED_HARDWARE` and `UACPI_OVERRIDE_ATOMIC`) and publishes
  each present device (`_STA`) under its `_HID`/`_CID` with the resources its
  own `_CRS` returns; the byte scanner that took the first static `_CRS` within
  512 bytes of a `_HID` is gone. Operation regions: PCI_Config through
  `pci_config_read` and `pci_config_write_width`, which writes a byte or word
  as one access of that width, so write-1-to-clear bits beside it survive
  (#483; acpi-bus declares `pci.config`), SystemIO under the new
  `acpi.opregion` capability (kind 17; a kernel deny-list keeps AML off the PCI
  configuration ports, the PICs, PIT and ELCR, and every port another process
  holds), SystemMemory through `phys_map` (firmware ACPI memory only). The RSDP
  is named by the new `acpi_rsdp_phys` host call and read from the kernel's
  preserved copy. acpi-bus signals ready before it enumerates, and
  device-manager's bring-up goes on to storage without waiting for the scan;
  the scan's end re-drives the ACPI rules (#476, tested by
  `test_acpi_scan_off_boot_path`). Port accesses under `acpi.opregion` are
  authorised byte by byte; `io.port` decides by the addressed port. Baseline: QEMU x86_64 publishes the
  same devices as before (COM1 only, per `_STA`); Bochs publishes the PS/2
  keyboard at 0x60/0x64 IRQ 1, the mouse IRQ 12, COM1 0x3F8 IRQ 4 and COM2
  0x2F8 IRQ 3; `test_acpi_enum` (method `_CRS`, `_STA` over PCI_Config, a
  static `_CRS` control) and the `acpi.opregion` cases of `test_capability`.
  Not yet: SCI/GPE/Notify (no ACPI events), SystemMemory over MMIO, and
  EmbeddedControl/SMBus/GPIO regions.

- PCI and ACPI bus services enumerate devices for policy-driven startup. Active
  device coverage includes ATA, FAT, framebuffer, PS/2 keyboard/mouse, serial,
  RTC, `virtio-serial`, `virtio-rng`, `virtio-net`, and `virtio-blk`.
- Audio (doc 39, Phase 1): the `audio` service (Zig, class `audio`) mixes any
  number of client streams -- U8 or S16LE, mono or stereo, 8-48 kHz, converted
  and linearly resampled to S16LE stereo 48 kHz, summed in 32 bits under a Q16
  master volume -- into one device stream on the first `pcm` provider. The
  virtio-snd driver (`src/drivers/sound/virtio_snd`, `1AF4:1059`, both
  architectures, MSI-X) is that provider: it maps the service's device ring
  with `xfer_buffer_map_borrow`, copies each 10 ms period into its own DMA
  region, and reports every played period. `play <file.wav>` and
  `play --tone <hz> [--ms <n>]` are the first client, through the Zig binding
  `src/libc/zig/audio.zig`. `tests/test_audio_playback.py` (battery `audio`)
  measures QEMU's WAV recording of the card: a tone, the converted sample WAV
  and both mixed play with every frame once, on x86_64 and
  aarch64. The AC'97 driver (`src/drivers/sound/ac97`, `8086:2415`, x86_64,
  INTx) is the second provider; both drivers serve the protocol through
  `pcm_server.zig`, and the same recording test runs over each card. Doom plays
  its sound effects through the service (`examples/c/doom/doom_sound.c`,
  doomgeneric's `DG_sound_module`, the first user of the C client header).
  Streams carry their own Q16 volume
  (`AUDIO_IPC_SET_STREAM_VOLUME_REQ`) and answer a position query
  (`AUDIO_IPC_POSITION_REQ`: frames the card played, frames in flight); both
  client bindings render on `AUDIO_IPC_SPACE` through a renderer, which `play
  --tone` and Doom's effects use. `play --volume <percent>` and the position
  report before close are covered by the recording test. Intel HDA and capture
  are open (#452, #454). The midi service (`src/services/midi`, class `midi`,
  TinySoundFont) plays Standard MIDI Files with the General MIDI SoundFont the
  build downloads pinned (GeneralUser GS by default, a Kconfig choice), one
  audio stream per song rendered on space, its clock the frames rendered;
  `play file.mid` uses it and `tests/test_midi_playback.py` measures it. Doom
  chooses its music by its music device: by default (the Sound Blaster) it
  plays OPL music, chocolate-doom's OPL driver (`libs/chocolate-doom`) on a
  Nuked-OPL3 emulator (`libs/nuked-opl3`) rendering into Doom's own 48 kHz
  stream on space (`examples/c/doom/doom_opl.c`), about 70 ms of CPU per
  second of music on WARP under HVF and slower than real time under TCG;
  `-music midi` plays through the midi service instead (`DG_music_module` in
  `doom_sound.c`, MUS converted by the engine's `mus2mid.c`). `sysinit.rc` creates `/tmp`, where the OPL
  driver hands each song to its MIDI reader. `DoomOplSoundTest` and
  `DoomSoundTest` check that the title song is in the recording before the
  demo's first effect, one per backend. Under TCG the midi service renders
  slower than real time and the audio service's space announcements keep its
  queue full, so Doom's song changes through it are refused until that
  changes (#502). `play` decodes Ogg Vorbis, MP3 and FLAC through
  libaudiocodec (`src/libaudiocodec`: stb_vorbis, dr_mp3 and dr_flac from the
  `libs/dr_libs` subtree), chosen by the file's first bytes; the file is read
  whole and decoded on space, bounded per announcement.
  `tests/test_audio_decoders.py` measures one tone per format in the
  recording and `tests/unit/test_audiocodec.c` pins the decoders on the host.
  `play --start <ms>` begins a file part way in: decoders seek
  (`audiocodec_seek`; MP3 through a seek table built on the first seek) and
  the midi service answers `MIDI_IPC_SEEK_REQ` (events before the target
  replayed without their notes) and `MIDI_IPC_POSITION_REQ`. The media player
  (`src/utils/player`, Zig, libui) plays a playlist with a display and level
  visualizer, seek and volume sliders and transport keys; explorer opens
  sound files in it, and its Add asks the system file chooser
  (`src/services/filechooser`, `FILECHOOSER_IPC_OPEN_REQ`: a request in a
  client-owned buffer, a deferred answer with a path list), shown over the
  player as a transient window (`GFX_IPC_SET_WINDOW_PARENT`).
  `tests/test_player.py`, `tests/test_filechooser.py` and
  `tests/test_window_parent.py` cover them. libui gained a SLIDER, code-side
  list selection, a text input's Enter, hidden-at-open windows and media
  icons. A sound file opens in the player through its app manifest's
  `documents` (#527), its path the player's only argument.
- Capability policy covers I/O ports, IRQs, shared memory, and DMA in both
  runtimes. Driver-owned pinned DMA regions and a transport-neutral `vring`
  core support virtqueues. The `vring` core allocates and releases chained
  descriptors (`vring_alloc_chain` / `vring_free_chain`, bounded by
  `VRING_MAX_CHAIN`), which is what a request spanning several buffers needs.
- `virtio-blk` is the first WASM device driver written in Zig, and the first
  built on the coroutine runtime rather than a blocking loop. Its manifest entry
  is `async_initialize`, so the libsys async-service runner owns the endpoint,
  the event loop and the pump; the driver supplies only a `prepare` hook and a
  root task. It takes its device identity from the device-manager startup args,
  negotiates the legacy PCI device, and serves `BLOCK_IPC_IDENTIFY_REQ`,
  `BLOCK_IPC_READ_REQ`, `BLOCK_IPC_WRITE_REQ`, `BLOCK_IPC_READ_ZC_REQ` and
  `BLOCK_IPC_FLUSH_REQ` over a single requestq.
- `virtio-blk`, `virtio-snd` and `ac97` bring themselves up without a
  synchronous request: `prepare` does the local work (probe, feature
  negotiation or controller reset, which stops a previous instance's DMA) and
  sends the `pci` lookup; MSI-X query and bind, or the pin routed and INTx
  armed, then the queues, the device-manager inventory lookup, the class
  registration and READY follow as loop requests, each matched by sender and
  request id. A driver registers its class only once its device can move data.
- One endpoint carries everything `virtio-blk` waits on. The event loop drains a
  single receiver and demultiplexes, so the block service is registered ON the
  runner's endpoint and the interrupt is routed TO it; the driver owns no select
  set, no drain loop and no timed wait. Its message handler accepts or refuses a
  request and reaps completions, then wakes the root task by settling a promise.
- Concurrency lives in that root task, not in a coroutine per request. The
  runner polls whenever the ROOT is parked and its poll blocks until an event
  arrives, so a ready child task would sit unresumed until an unrelated message
  happened to come in. The root task instead owns a slot table and keeps up to
  eight chains on the queue at once, parking only when every slot is idle.
- A `virtio-blk` request is a three-descriptor chain (header, data, status byte)
  whose data descriptor points straight at the CALLER's mapped borrow, or at
  the driver's own staging region when the grant cannot be mapped. A chain the device has not reported still
  belongs to it and virtio cannot withdraw one, so a lost completion is terminal
  rather than retryable: the driver resets the device and refuses every later
  request with `WASMOS_ERR_VIRTIO_BLK_NOT_READY`, instead of recycling
  descriptors the device could still complete into a client's buffer. It
  registers under the `block` service CLASS with the disk's canonical id
  (`block:virtio-blk:<unit>`) as its concrete name, so every virtio disk's
  instance holds a name of its own; the plain `block` name stays with the ATA
  driver, which holds the boot disk.
  Failures are reported as packed `WASMOS_ERR_VIRTIO_BLK_*` codes.
- `wasmos_sys_event_loop_t` gained a clock: `poll_timeout_ms` bounds how long a
  poll parks with nothing queued, and `on_timeout` runs when the window elapses.
  Without it a reactor could express "wake me when something happens" but not
  "wake me anyway in 250 ms", so anything needing a deadline had to drive its own
  pump -- which is how `net-stack` still advances its lwIP timers. Zero keeps the
  original park-until-a-message behaviour, so existing loops are unaffected.
  `virtio-blk` arms it only while requests are outstanding and uses it to age
  them, which is what reconstructs the deadline its blocking version had.
- `virtio-blk` binds an MSI-X vector through `pci-bus` for its completion
  interrupt, and routes INTx only when the device or the bus service offers no
  vector. That is a correctness property rather than a latency one: with
  `virtio-net` and `virtio-rng` both on MSI-X, an INTx `virtio-blk` would be the
  system's only INTx consumer, sharing a line with the PIIX4 power-management
  bridge that nothing services -- the shape of the IRQ 11 livelock this tree
  already fixed. Enabling MSI-X inserts two vector registers at 0x14/0x16 and
  shifts the device configuration from 0x14 to 0x18, so the capacity read goes
  through an accessor. `test_virtio_blk.py` boots BOTH paths (the second with
  QEMU `vectors=0`) and asserts the geometry each way, so a hardcoded
  configuration base fails one class or the other.
- Zig drivers reach the driver-side surface through `src/libc/zig/driver.zig`
  (granted I/O ports, pinned DMA regions, IRQ routing, MSI vectors, service
  lookup and registration, and the ready handshake) and `src/libc/zig/vring.zig`.
  It deliberately offers no receive loop, select set or drain: a driver is an
  async service, and serving work belongs in a coroutine parked on a future. Its
  one blocking call is documented as bring-up only, for the window before the
  runtime exists. The vring binding contains no ring
  logic: `vring_shim.c` compiles the static-inline C core into the module and
  re-exports it, so a Zig driver and a C driver drive a device through the same
  implementation. The generated Zig ABI (`abi/generated/zig/`) supplies the
  host-call signatures, opcodes and error codes.
- A block device is identified by the PAIR (backend, unit), not by a unit alone.
  Units are BACKEND-LOCAL -- ATA numbers its drives 0 and 1 and a virtio-blk
  device calls its only disk 0 -- so a bare unit names two different disks once
  more than one backend is present. `BLOCK_BACKEND_*` (`abi/constants.yaml`)
  travels in arg3 of `DEVMGR_PUBLISH_BLOCK_DEVICE`, the device-manager inventory
  keys records on the pair, and a block rule selects with `DRIVER=="ata"`
  alongside `ATTR{unit}`. The shipped rules are qualified: an unqualified
  `ATTR{unit}=="0"` would match both the ATA boot disk and a virtio disk and
  mount a filesystem twice on `/boot`.
- The `block` service CLASS holds one instance per DISK, numbered
  `(backend << 8) | unit` -- ATA's drives are 256 and 257, a virtio-blk disk is
  512. The number is DERIVED from what the disk is rather than handed out at
  registration, so it is the same every boot whatever order the drivers probed
  in, and a client can decode it back into the pair a rule names. ATA registers
  once per present drive (the class registry admits several instances from one
  owner) and keeps the plain `block` NAME as a compat alias, because `fs_fat`
  still resolves its backend by that name.
- Identifying a disk does not claim it. ATA binds a client endpoint to one unit
  exclusively so two filesystems cannot write one drive, but that guard used to
  cover `BLOCK_IPC_IDENTIFY_REQ` as well, which made a mounted disk unqueryable
  -- the opposite of what discovering it by class is for. Transfers are still
  refused, now with `WASMOS_ERR_BLOCK_DEV_UNIT_CLAIMED` rather than a bare `1`;
  ATA's block replies are packed `block_dev` codes throughout.
- `fs_fat` resolves its disk through the `block` CLASS, at the instance encoding
  the (backend, unit) the device manager spawned it for. The plain `block` NAME
  is gone: a name resolves to ONE provider system-wide, so holding it made the
  ATA controller the only disk any filesystem could reach. Its manifest no
  longer declares `required_endpoint_name`, which the process manager resolved at
  spawn time and which tied the driver to that one name before it even ran.
- The device manager tells a filesystem driver about the DEVICE that matched
  (`driver=<name> unit=<n>`), not about the rule's pattern. A wildcard rule has
  no unit of its own, and passing the pattern handed the driver 0xFF as a unit
  number.
- Every block_fs rule of a rule set now reaches the process manager through the
  path+caps opcode that carries those startup args, not just the first. The
  device manager armed the next rule from inside the completed rule's handler and
  then cleared `active_rule_spawn_*` on top of it, leaving `rule_spawn_pending`
  set with kind `NONE`; a kind-NONE rule spawn falls to
  `PROC_IPC_SPAWN_PATH_SYNC`, whose ABI carries no arguments at all. The driver
  came up unable to name its disk and parked, and only mounted on the tenth
  attempt once nine spawn timeouts had reset the tracking and re-armed the rule
  properly. The tracking is cleared BEFORE the re-drive, and an armed spawn
  without a kind is reported rather than silently downgraded.
- A match is reported by whichever of the two paths made it: the live publish,
  and the re-scan of already-registered devices that runs when a later rule set
  loads. Both matter because the override rules live on `/boot` and cannot load
  until the boot volume is mounted, so a second disk publishing inside that
  window is matched only by the re-scan. Reporting from the publish path alone
  made that outcome silent while the mount itself succeeded, which reads in a
  boot log as a rule that never matched.
- `fs_wfs` resolves its disk the same way `fs_fat` does: the `block` CLASS at the
  instance encoding the `(backend, unit)` from its `driver=`/`unit=` startup args,
  with no `required_endpoint_name` in its manifest.
- A WFS volume mounts over virtio-blk as well as ATA, and the same image reads
  identically through both. `tests/test_wfs_virtio_blk.py` attaches `<build-dir>/wfs.img`
  a second time as a virtio-blk device pinned to PCI slot 6, so both mounts come
  up in one boot and are compared against each other rather than across runs. It
  is also a THIRD block_fs rule, which is more pressure on the rule-arming order
  above than the two rules that exposed it.
- `virtio-blk`'s IDENTIFY reports the unit it publishes rather than a constant 0.
  A filesystem driver resolves its mount point by asking the device manager which
  rule covers the unit IDENTIFY named, so the constant sent it to whichever rule
  covered unit 0 and its mount never came up -- the same mistake the driver's own
  derived-identity note argues against, in a second place in the same file.
- A WFS `fs.backend` service name carries all three digits of its unit. A
  virtio-blk unit is `(slot << 3) | function` and so reaches 255, where two digits
  named the wrong service.
- An object's extent map GROWS in both directions the format allows. An inline
  object outgrowing `WFS_INLINE_DATA_MAX` (144 bytes) is promoted to an extent
  map: its bytes are copied into a first data block and the flag cleared before
  the write proper begins. An object outgrowing the record's six extents is
  promoted to an extent tree, and further extents are inserted into its leaf,
  coalescing with the record they follow so a sequential append stays one extent.
  Both mattered more than the six-extent ceiling suggested, because a file created
  in the OS starts INLINE (`wfs_alloc.c`) and so could previously never exceed 144
  bytes, nor reach an extent map at all.
- The two maps stay exclusive (§9): a promotion writes the leaf, then names it and
  zeroes the inline array in one update, so no reader can find two answers for one
  logical block. A promotion also SORTS what it moves, since the inline array is
  scanned linearly and may be appended to in any order while a tree's descent
  requires the order.
- Releasing an object whose map is a tree walks its leaf: `wfs_extent_trim_task`
  detaches one run per step, rewriting the leaf without it BEFORE the run is
  released, so an interruption leaks blocks rather than freeing one a live extent
  still names. Both `unlink` and `truncate` use it, and a leaf left empty is
  released with the object put back on an inline map. Without this a file past six
  extents would have been undeletable and its blocks unreclaimable.
- Phase 2 (§23) is complete except one ceiling: a tree grows to a SINGLE leaf, so
  an object stops at `wfs_extent_leaf_capacity()` extents -- 170 at a 4096-byte
  block size, against six before. Splitting a leaf and adding an interior level
  are not implemented; the reader already walks interior nodes, and nothing writes
  that shape, so no volume this driver makes can contain one.
- Truncation is complete in both directions the format allows. A tree-mapped
  object shrunk to a size INSIDE a block keeps that block and zeroes its tail,
  resolving the physical block behind the logical one by descending the tree
  through `wfs_extent_task` -- the same walk a reader makes -- so a tree truncates
  to any size rather than only a block boundary. An INLINE object a grow takes
  past `WFS_INLINE_DATA_MAX` is promoted the way a write past it is. The tree route
  also marks the volume dirty before its first leaf rewrite, as the inline route
  always did.
- The interactive QEMU targets (`run-qemu`, `run-qemu-ui`, `run-qemu-debug`) boot
  with two WFS volumes: `/wfs` over ATA and `/vwfs` over virtio-blk, so one
  filesystem is reachable over both transports from the CLI. The virtio volume is
  a SECOND image (`<build-dir>/wfs_virtio.img`, its own UUID) rather than the same file
  attached twice: both mounts are writable in an interactive run, and two writers
  on one backing file corrupt it. `wfs_virtio.img` carries its volume in a GPT
  partition (`make_gpt_image.py --volume`) where `wfs.img` is a bare volume, so
  WFS runs on both shapes; `tests/test_wfs_virtio_blk.py` writes through the
  partition (`wfs_write_smoke /vwfs`), journal barriers included. The test targets are unchanged and keep their
  single ATA volume; `tests/test_wfs_virtio_blk.py` covers the virtio path there
  with per-drive snapshot overlays instead.
- WFS has a METADATA JOURNAL (`wfs_journal.c`, spec §14) and CRASH RECOVERY
  (`wfs_recover.c`, §21). A transaction writes each changed metadata block into
  the log, then a descriptor naming every image, then a COMMIT block, and only
  then checkpoints the images to their real addresses and advances the log tail.
  A crash before the COMMIT discards the transaction; one after it is finished by
  the next mount. File DATA is not journaled (§17): after a crash the metadata is
  consistent, but a block newly allocated to a file may hold what it held before.
  Revoke records are written (§18), and replay honours §21's `>=` rule -- an image
  journaled by the same transaction that revoked its block is skipped, which is
  what stops stale metadata being replayed over a file that has since been given
  the block.
- Reads inside an open transaction see the transaction's own writes. The block
  layer takes a REDIRECT (`wfs_block_set_redirect`) that maps a journaled target
  to the log block holding its image, installed at begin and cleared at commit.
  Without it a read-modify-write repeated inside one transaction -- a bitmap block
  touched twice -- would work from the pre-transaction content and lose the
  earlier change.
- ONE transaction is live at a time: the driver runs the whole of §14's sequence
  before the next begins, so the log is empty between transactions and its tail
  never leaves the first log block. That is a policy, not a format restriction;
  the format permits a chain of live transactions retired by a lazy checkpoint.
  Recovery refuses a chain rather than half-applying it, because §21's three
  passes -- a revoke table built over the whole replay set before any image is
  applied -- are what a chain needs, and nothing writes one yet.
- The barrier between §14's steps is a real cache flush. `BLOCK_IPC_FLUSH_REQ` /
  `BLOCK_IPC_FLUSH_RESP` carry it, `wfs_block_flush_begin` issues it, and the
  commit task awaits one at steps 2, 4 and 6; §21's replay awaits one before its
  tail retires the replayed writes. Awaiting each reply before issuing the next
  orders only what the DEVICE saw, which a volatile write cache is free to commit
  in another order -- so ordering alone left a COMMIT able to reach media ahead of
  the images it names. Both backends serve it: `ata` issues ATA CACHE FLUSH, and
  `virtio-blk` negotiates `VIRTIO_BLK_F_FLUSH` and issues `VIRTIO_BLK_T_FLUSH`,
  answering success without a queue entry when the device did not offer the
  feature and therefore has no volatile cache to commit.
- Every mount reads the journal superblock, clean or not: a transaction cannot be
  opened without the log's geometry and tail. §15's skip is of the replay SCAN,
  and a clean volume still never walks the log. A volume whose log does not
  validate mounts READ-ONLY rather than being refused -- every structure a reader
  touches is intact, and the log is a region only a writer needs.
- `tests/test_wfs_clean_unmount.py` is the only suite whose guest writes reach
  real media: it owns a scratch copy of the volume and clears `wfs_snapshot`, so
  the journal's barriers become cache flushes the host honours. Everything else
  runs against `snapshot=on`, where a flush returns instantly. Two classes, four
  boots -- a clean halt must leave the volume CLEAN, and a killed machine must
  not -- because the clean assertion means nothing without the second.
- `halt` and `reboot` run an orderly shutdown before the machine goes down.
  `fs-wfs` reconciles the superblock's free counters and records
  `WFS_STATE_CLEAN`, which is the only thing that tells the next mount its log
  holds nothing to replay (§15). Without it every volume ever written stayed
  DIRTY for life and walked an empty log on every later mount. `fs-fat` takes
  part as well: its quiesce is an op queued behind every request it has already
  accepted, and it flushes the device's write cache (`BLOCK_IPC_FLUSH_REQ`)
  before answering, printing `[fat] flushed mount=<path>`. FAT writes are issued
  as they arrive, so the cache is the only thing left to commit. An unmount from
  fs-manager runs the same quiesce. `tests/test_fat_shutdown.py` checks every FAT
  mount of a boot.
  The mechanism is `WASMOS_IPC_SHUTDOWN_REQ` / `_DONE` and a process-manager
  sequence that tells each participant before everything it NEEDS by its
  manifest's `[deps]` -- resolved through the name and class registries, and
  through processes that are not participants -- and otherwise in reverse spawn
  order (`shutdown_order.c`, host-tested in `test_shutdown_order`; the needs are
  read from the image each app slot keeps until reap). The order is logged as
  `[pm] shutdown: order <n>: <name> (pid N)`. Participation is opt-in via
  `WASMOS_SVC_FLAG_WANTS_SHUTDOWN`, because the sequence is sequential and a
  participant with nothing to persist would spend a deadline saying so. See
  `docs/architecture/15-drivers-and-services.md`, "Orderly Shutdown".
- A volume that was not unmounted cleanly has its log replayed at mount and then
  mounts WRITABLE: `needs_replay` is discharged rather than latched, and every
  metadata writer runs inside a transaction, so what an interrupted one left
  behind is in the log and the replay is what repairs it. A volume that mounted
  from a BACKUP superblock is the exception -- a backup's `state` is stale by
  construction, so the replay runs unconditionally and the volume stays read-only
  whatever it finds.
- `tests/unit/test_wfs_journal.c` and `tests/unit/test_wfs_recover.c` cover both.
  The recovery suite models a crash as a STOPPED DEVICE -- the transaction runs
  for a chosen number of block requests and everything past that fails, so the
  image holds exactly the writes that landed -- and then remounts from that image
  with a cold block cache. Hand-building a log instead would test the test, and
  would keep passing if the writer's layout drifted away from the reader's.
- EVERY WFS METADATA WRITE now runs inside a transaction, so phase 3 (§23) is
  complete and a volume that was not unmounted cleanly mounts WRITABLE again
  after its replay. `wfs_alloc.c`, `wfs_extent_write.c`, `wfs_write.c`,
  `wfs_truncate.c` and `wfs_namespace.c` stage their blocks through
  `wfs_txn_stage_begin`/`_take` -- deliberately the same begin/take shape as the
  block layer's, so converting a write was swapping one call for another with the
  awaits already in place. File DATA keeps writing straight to its block (§17):
  the block a write lands in, the block an inline promotion moves bytes into, and
  the tail a truncation zeroes are all data.
- WHAT WFS DOES NOT DO, so the phase count is not read as completeness. All four
  phases (§23) are implemented; these are format features and quality-of-service
  the phases never listed:
  no way to CREATE a hard link (§19, #339, though
  `link_count` is maintained and checked); timestamps are the epoch on any
  guest-written volume, because the driver has no clock (#340); a full-block
  overwrite still reads the block first (#342); an inconsistency found outside a
  journal replay is reported but not recorded as `WFS_STATE_ERROR` (#341); an
  extent tree stops at one interior level; each metadata operation is its own
  transaction (#234); and no guest can create a volume, only mount one (#352).
  Two are visible from outside and worth knowing before reading a failure: the
  `mount` listing names every WFS volume `fs-fat`, because fs-manager derives
  that label from the backend KIND rather than from the driver; and a WFS mount
  rule still names a disk and a unit, because a raw formatted disk is not a
  partition and nothing publishes it as a volume yet.
- PHASE 4 IS COMPLETE (§23): inline data was already implemented and in use, and
  `fsck.wfs` (`src/utils/fsck_wfs`) is the checker. Its core is compiled twice --
  into the guest utility and into `tests/unit/test_wfs_fsck.c`, which runs it
  against volumes `mkfs_wfs` actually produced rather than hand-built fixtures.
  It repairs only what §24 calls derived: the bitmaps are rebuilt from a walk of
  the object table, the free counters recomputed from the bitmaps, and `state`
  cleared only when nothing structural was found. Structural damage is reported
  and left alone -- rewriting a failed record means inventing content, and a
  checker that invents content turns a diagnosable volume into a plausible one.
  A run cannot examine a MOUNTED volume: the block driver binds a unit to one
  client exclusively, so a disk a filesystem driver holds is refused before a
  sector is read.
- Formatting is still HOST-ONLY (`src/tools/mkfs_wfs`): a running guest can
  mount, read, write, recover and now CHECK a WFS volume, but cannot create one.
  `mkfs.wfs` is tracked in #352 and is the same shape as `fsck.wfs` --
  a utility under `src/utils` over a core shared with the host suites. The
  synchronous sink is no obstacle: a one-shot utility may block on a BLOCK
  request, as `blkinfo` and `fsck.wfs` both do. Only a SERVICE may not.
- The transaction is opened and closed by the OPERATION, never by the participant
  it composes. `wfs_txn_open`/`wfs_txn_close` wrap the five namespace operations
  inside `wfs_namespace.c`, and `wfs_write_run`/`wfs_truncate_run` wrap the other
  two; a participant run without one is refused rather than opening its own,
  because a create that allocated an object in one transaction and inserted its
  directory record in a second is exactly the pair a crash could separate.
- The volume is marked WFS_STATE_DIRTY by `wfs_txn_open`, which is now the single
  owner of that flag -- the per-allocation and per-write marks are gone. The order
  is load-bearing: a mount reading a CLEAN volume never looks at the log (§15), so
  a transaction committed before the flag landed would be one whose half-finished
  checkpoint nothing would ever complete. `wfs_txn_stage_begin` refuses an
  unmarked volume rather than trusting the caller.
- Freeing a run that held METADATA revokes each of its blocks (§18):
  `wfs_free_ctx_t` carries a `metadata` flag, set where an extent-tree leaf is
  released and where a DIRECTORY's blocks are freed. A file's blocks were never in
  the log, so they have no image to bar.
- `test_wfs_recover.c` proves the conversion rather than assuming it. It runs a
  real `wfs_ns_create` with the device stopping at EVERY one of its block
  requests in turn -- the count is measured first, so the sweep cannot silently
  stop short as the writer changes -- and requires the remounted volume to be
  consistent at each: the name resolves to an object the bitmap agrees is
  allocated, or it is absent, and group 0's free counters still agree with its
  bitmaps. That second half is what a non-journaled writer fails, and it was
  confirmed to fail: un-journaling one descriptor write turns the sweep red at six
  crash points.
- A transaction carries at most `WFS_TXN_MAX_TARGETS` (24) BLOCKS, not writes. A
  block staged twice replaces its image, so a run of allocations in one group
  costs one bitmap target and one descriptor target however many times it touches
  them. An operation past the bound is refused whole with
  `WASMOS_ERR_FS_TXN_FULL`; the reachable case is deleting a file whose extents
  span more than about eleven block groups, which at a 4096-byte block size is
  past a gigabyte.
- The physical frame allocator reserves the kernel image by PHYSICAL address and
  spans `__kernel_end`. The link symbols are higher-half virtual, so the previous
  reservation overlapped no frame and protected nothing; the 64 KiB BSP boot stack
  past `.bss` is reserved by address only in `linker.ld`, so no PT_LOAD covers it,
  the firmware still reports those frames as conventional memory, and a low
  allocation large enough to miss the earlier extents was handed the stack the
  kernel was running on.
- One matcher decides whether a block rule applies to a device. There were two --
  a walk over known devices and a copy inside the publish handler -- and the
  publish copy, which is the path a live device takes, never compared the
  backend. A rule naming one backend could be queued for a disk on another; it
  was masked only because ATA publishes before any other backend, so the boot
  mounts were already claimed.
- `blkinfo` (`/system/utils/blkinfo`) enumerates the `block` class, reports each
  provider's backend, unit and geometry, and reads a sector;
  `--write <instance> <lba>` overwrites that
  sector with a pattern and reads it back, which is how the write direction is
  exercised from the shell. It takes the INSTANCE of the disk to write and
  touches only that one -- it enumerates the boot disk now, so a tool that wrote
  to every provider it found would be a footgun.
- `virtio-net` initializes RX/TX queues, routes its IRQ, exchanges an ARP
  self-probe through QEMU SLIRP, and supports pull plus notification-hinted RX
  delivery. The current INTx electrical configuration is incomplete, so
  consumers must still poll defensively after notification.
- `virtio-rng` registers the `hrng` service class and fills caller-owned
  transfer buffers. WASM and native `libsys` expose callback-based byte-array,
  raw-`uint32_t`, and `[0, 1)` float requests through their event loops.
- `net-stack` is a native lwIP baseline: it discovers `virtio.net`, reads MAC
  and link state, configures `eth0` as `10.0.2.15/24` with gateway `10.0.2.2`,
  and bridges Ethernet frames through driver-granted transfer buffers. RX uses
  poll plus notification hints, and the idle loop advances lwIP timeouts. It
  starts from the device-manager boot rule, registers `net.stack`, and discovers
  `virtio.net`/`hrng` through asynchronous control-endpoint requests while
  draining socket IPC. It seeds `LWIP_RAND()` from the `hrng` service when
  available and maps the persistent TX/RX
  descriptor for its IPv4 UDP/TCP PCB control plane. The versioned ring-backed socket-pool core (`socket.c`)
  validates the persistent TX/RX grant descriptor, attaches rings, and
  exercises lifecycle transitions in a host unit test. Connected UDP sockets
  now drain TX datagram records into `udp_sendto` and write receive callbacks
  back into the RX ring with `NET_IPC_RX_NOTIFY`; the SLIRP UDP echo test covers
  that route. Stream (TCP) sockets connect asynchronously: `NET_IPC_CONNECT`
  starts the handshake, and the reply is deferred until the lwIP `connected`
  (or `err`) callback fires. TX-ring bytes stream through `tcp_write`/
  `tcp_output` with `tcp_sndbuf` backpressure (peeked, consumed only once
  accepted, resumed from the `sent` callback); inbound segments copy into the
  RX ring and acknowledge via `tcp_recved`, refusing with `ERR_MEM` when the
  ring is full so lwIP retains and redelivers. `NET_IPC_CLOSE` first drains
  the TX ring into the transport, because the client's last write and its
  doorbell ring may still be pending (#1106). A connected stream socket then
  lingers (`NET_SOCKET_LINGER`, #1107): net-stack keeps the pcb and the ring
  borrows, drains the stream up to the ring's write index at the close on each
  lwIP `sent` callback and 500 ms poll, closes the pcb (FIN) once it has taken
  the stream (and, for TLS, mbedTLS has flushed its last record), and aborts
  when bytes of the stream are lost (the ring was revoked before they were
  taken), on inbound data, or after 30 s without progress; the CLOSE reply is
  immediate. `test_net_stack_tcp_server_e2e` closes right after a write, and
  right after filling a 16 KiB TX ring (several send buffers), and checks that
  the peer receives every byte and then the FIN. UDP and packet TX drains drop
  records beyond the driver's four free TX slots (#1125). The SLIRP TCP echo
  test covers connect + stream + echo. Server-side TCP is wired too:
  `NET_IPC_LISTEN` turns a bound stream socket into a listening pcb, and
  `NET_IPC_ACCEPT` posts a client-owned ring pair as an accept slot; the lwIP
  accept callback pairs an inbound connection with the earliest posted slot,
  answers the deferred ACCEPT with the accepted socket id, and rejects (RST)
  when no slot is posted. Each posted ACCEPT is one accept slot, so a server
  pre-posts several to accept several connections. A SLIRP hostfwd e2e test
  drives host->guest connect + accept + echo. `ringbuf.h` and the WARP pinned
  shared-memory mapping baseline are ready for the planned per-socket
  shared-memory data plane; that mapping must not be revalidated as
  a networking prerequisite unless its implementation changes.

## Graphics and User Interface

- The graphics stack comprises framebuffer driver, software compositor,
  shared-buffer windows, input routing, clipping/damage redraw, window chrome,
  cursor, and system/menu bars. Window flags are composable (`TOPMOST`,
  `NO_CHROME`, `INVISIBLE`, `PASSTHROUGH_ZERO`, `NO_ACTIVATE`, `NO_CONTENT`,
  `NO_TASK_LIST`, the layer, space and fullscreen flags; gfx_ipc.h).
- A `SYSTEM_MODAL` window (owner holds `system.control`, one at a time) takes
  the focus and every pointer event while visible, over the scene beneath it
  frozen, blurred and darkened; it lifts on hide, flag clear, destroy or its
  process's end, and the focus returns (doc 20, "System-Modal Windows";
  `tests/test_system_modal.py`). The workbench's launch confirmation (#557) is
  its user. The compositor asks the requester's capability through the native
  API's `ipc_endpoint_has_cap` (ABI 18).
- Window events are pulled (#603, doc 20 "Event Delivery"): the compositor
  keeps a bounded queue per owner endpoint (64 events; a full queue drops that
  endpoint's own oldest, pointer motion for one window coalesces), tells the
  endpoint once with `GFX_IPC_EVENTS_PENDING`, and the client fetches batches of
  `gfx_event_record_t` with `GFX_IPC_FETCH_EVENTS` into a buffer it owns and
  lends WRITE until the queue is empty. One client not fetching no longer holds
  up or displaces another's events. The compositor checks the buffer is the requester's
  with the native API's `xfer_buffer_lent_borrow` (ABI 19). Clients use the
  event pump `wasmos/gfx_events.h` (libui, gfx_smoke, doom; Zig
  `coroutine.zig` `GfxEvents`); the AssemblyScript libui and tetris fetch the
  same way. `GFX_IPC_PUSH_EVENT` is retired.
- Spaces (#599, doc 20 "Spaces"): the compositor shows one space at a time,
  ordered positions with the shell's `ALL_SPACES` windows (bar, desktop) on
  every one. Ctrl+Left/Right switch (unless the focused window holds
  `GRAB_SPACE_KEYS`); the workbench's **Space** *n*/*count* menu makes and
  removes plain spaces (`GFX_IPC_SPACE_*`, `GFX_EVENT_SPACES`). `FULLSCREEN`
  and `FULLSCREEN_WITH_BAR` give a window a space of its own after its own,
  without or with the bar, and restore it on clearing. The bar keeps its strip
  (`RESERVE_TOP`): maximize fills the area below it and stays an ordinary
  window. Tests: `tests/test_spaces.py` (`examples/c/spaces`),
  `tests/unit/test_gfx_spaces.zig`. Not yet: an overview of all spaces, moving
  windows between spaces, swipe gestures (#581).
- `libui` has one canonical tree at `src/libui/`. Its component base owns common
  tree state; component vtables own type-specific layout, render, event, popup,
  and destruction behavior. Existing consumers include `gfx_smoke` and `workbench`.
  `GFX_EVENT_KEY` carries `ascii | (scancode << 8)`, so key handlers decode it
  with `ui_key_char()` / `ui_key_scancode()` rather than using the packed code
  as a character; `tests/unit/test_libui_key_decode.c` pins that contract.
- `gfx_smoke` exercises multiple windows, close-event teardown, and libui;
  `workbench` (`src/services/workbench`), the desktop shell that owns the
  menu bar, exercises popup/window interactions. Both start after the
  compositor is ready when present in `sysinit`: gfx_smoke spawned, workbench
  as a supervised unit (`/boot/system/services/workbench.wap`).

- `doom` (`examples/c/doom`) runs doomgeneric (`libs/doomgeneric`, an unmodified
  subtree): the platform layer drives the compositor entirely through
  event-loop intents (window, client-owned surface, present, title) and parks in
  `DG_SleepMs` on its own select set. The game data is `games.img`, a 512 MiB
  WFS volume mounted at `/games` by its uuid. Kconfig chooses the WAD pack the
  build downloads, pinned by checksum and cached in `.cache/doom`
  (`scripts/fetch_doom_wads.py`): Freedoom Phase 1 and 2, either phase alone,
  FreeDM, or id's shareware `doom1.wad` (from Debian's non-free package);
  `WASMOS_GAMES_EXTRA_WAD_DIR` adds WADs from a host directory, and
  `WASMOS_DOOM_IWAD` names the one Doom starts. Under
  aarch64 WARP with HVF it presents ~17 frames a second and shows its first
  frame within seconds of being spawned (`tests/test_doom.py`).
- Doom switches between its 640x400 window and fullscreen with Alt+Enter, the
  port's own hotkey (Alt alone still reaches the game as strafe). The choice is
  saved when made in `/games/doom/.wasmos.cfg`, the port's settings file:
  doomgeneric compiles Doom's own config load and save out, so the engine's
  settings never persist. `-fullscreen` and `-window` override the saved choice
  for one run. The window opens centred on the display. Fullscreen is
  `GFX_WINDOW_FLAG_FULLSCREEN`: a space of its own without chrome or the bar,
  at the display's size, and leaving it restores the window's space, place and
  size (#374, #375). The window holds `GRAB_SPACE_KEYS`, so Ctrl+Left/Right
  turn while firing instead of switching spaces. Every move or resize, the
  port's or the compositor's (fullscreen, maximize, drag), is answered with a
  new surface at the new extent, and the frame is scaled into it
  nearest-neighbour at 8:5 with black bars. The Options menu has no entry for
  it (the menu table is in the doomgeneric subtree).
- Doom plays with a WASD layout the port binds at start-up: W/S/A/D move and
  strafe, the left/right arrows turn, Space fires, E uses, Shift runs, Alt held
  strafes with the arrows. The port reports keys as themselves and sets the
  engine's play bindings, so menus, save names and cheats still get the
  characters typed. Quitting (F10, or the menu) runs the engine's exit
  functions and destroys the window: the port links with
  `-Wl,--wrap=I_AtExit` to register a correctly typed adapter for the one exit
  function the engine registers through a mistyped cast, and turns off the
  ENDOOM screen, whose exit function would `exit(0)` before the window is torn
  down.
- The vt forwards Ctrl, Shift and AltGr presses and releases on `vt-0` as keys of
  their own, so a gfx app can bind a modifier.
- `explorer [-v] [directory]` (`src/utils/explorer`) is the graphical file
  browser: a toolbar with back, forward, up and refresh icon buttons and a
  breadcrumb of the path (each segment opens that ancestor), a sidebar with
  Places (fixed locations, one click) above the folder tree expanded along the
  current path, and the entries in Name / Kind / Size columns with an icon per
  kind, folders first. Sizes arrive after the listing, one STAT per file, and
  only while no navigation or spawn is waiting. It never blocks on a reply: its
  fs-manager and process-manager requests run on the window's loop, and each
  answer advances a step machine (CHDIR, READDIR, tree levels, back to the
  displayed directory, sizes). The first listing starts once the window is
  open. A navigation started while another is in flight replaces it. A `.wap`
  starts detached (`PROC_SPAWN_PATH_FLAG_DETACH`, so the PM reaps it) and
  inherits the displayed directory as its cwd: a spawn waits for the fs session
  to be idle and a navigation for the spawn's answer, since the PM copies the
  cwd only after its package read. `-v` writes the status line to the console
  once a frame showing it is on screen with all its text (libui
  `complete_frame`), and reports a window that could not open;
  `tests/test_explorer.py` drives it that way.
- The fonts are generated by the build, not vendored: `scripts/fetch_fonts.py`
  downloads the pinned upstream files (`scripts/buildgen/font_sources.py`:
  the Roboto, Roboto Mono and Roboto Serif variable fonts from `google/fonts`
  and a Lucide release) once into `.cache/fonts` and writes static instances,
  the Lucide icon subset `icons.ttf` and the licences. The font service loads
  four faces (`FONT_ID_ICONS` is the fourth), each read in chunks into a
  buffer sized from its STAT, so a font is no longer limited to 256 KiB
  (`tests/test_font_service_large_font.py`). The reads are intents on the
  service's event loop, and readiness follows the last face.
- libui never waits for a reply: each window owns an event loop on its event
  endpoint, every compositor and font request is an intent on it, and
  `ui_open` / `ui_run` / `ui_pump` replace the blocking `ui_init` and wait.
  Text comes from a per-window run cache fetched one run at a time
  (`libui_text.h`, `tests/unit/test_libui_text_cache.c`); a frame missing text
  is held back for at most 100 ms. The explorer runs its filesystem and
  process-manager traffic on the window's loop. Menu popups are state machines
  on the same loop, and the menu bar reads its window list and the clock as
  intents; libui makes no blocking call. `ui_draw_icon` draws Lucide icons
  from the icon font through the same cache, one icon face per size.
  Components can be rounded, buttons carry an icon and a hover fill, and list
  and tree views share a styled row renderer (row height, flat rows, rounded
  selection and hover, an icon column, list columns under a header); the
  default style keeps the classic look (`tests/unit/test_libui_style.c`).
  Windows are double-buffered: libui draws into the surface of its pair that
  the compositor is not showing and swaps on a successful present, so no
  half-drawn or text-less frame reaches the screen (the compositor returns a
  replaced buffer to `allocated`, which makes the flip possible).
- libui fonts are per component: a component names a `FONT_ID_*` and a pixel
  size, each inherited from its parent when unset, and the window holds one
  face per (font, size), opened on first use; a refused face draws in the
  window's own font. A `CANVAS` component is painted by the application's
  callback with the clip narrowed to the canvas and receives keys while
  focused (`libui_canvas.h`, `tests/unit/test_libui_window.c`). The Zig
  binding (`src/libui/zig/libui.zig`) has the event-driven surface the C
  apps use -- `open` with a ready callback, `run`, `pump`, the window's
  `EventLoop` for the app's own handlers and intents, faces, the canvas and
  its draw calls -- over the shim, tested on the host by
  `tests/unit/test_libui_zig.zig`; the calculator uses it. libsys exports the
  loop's register / intent-send / intent-cancel for language bindings.
- Font handles are freed when the client that opened them ends (the kernel's
  `WASMOS_IPC_HANGUP` for its endpoint), and the handle table grows on the
  service's native heap instead of stopping at 16. Before, every window ever
  opened kept its handle, and a session that had opened about a dozen
  windows could no longer start a libui app
  (`tests/test_font_handle_reclaim.py`).
- The font service rewinds its stb_truetype arena before every glyph it
  rasterises, so a string's length no longer limits what is drawn. A glyph the
  arena cannot hold is left blank and reported once per boot in the kernel log
  as `[font] raster arena exhausted`.
- The graphical terminal (`terminal`, `src/utils/terminal/`, Zig over libui)
  hosts an unmodified `cli.wap` on a vt pseudo slot (doc 19, "Pseudo Slots";
  doc 20, "Graphical Terminal"). The terminal is the slot's master and runs
  the emulator itself: a fixed-layout Zig module whose link set loads
  `libc.wlp` and `libterm.wlp` (`libterm.zig`), fed from the slot's byte
  stream (a 64 KiB ring and a loop doorbell), with `cli.wap` spawned pinned
  to the slot. Cursor and editing keys are encoded by libterm (DECCKM, xterm
  modifiers); cells are drawn as the framebuffer console draws them (doc 20,
  "Cell Rendering"). `wasmos-zig` links such a module with
  `--import-symbols` after checking its C objects reach no undefined data.
  Shipped with it:
  - **Session:** the PM refuses a pin to a slot the spawner does not own
    (kernel pty owner registry); `exit` ends a shell on a pseudo slot only;
    closing the window or the shell's exit closes the slot, and the vt's
    hangup ends the shell while its children keep running.
  - **Geometry:** the grid follows the window (up to 160x64); a resize resizes
    the terminal and sets the slot's window size, which programs read; they
    are not told of a change (#425).
  - **Scrollback:** 1000 lines in the terminal, viewed with Shift+Page Up/Down
    or the mouse wheel (`GFX_EVENT_WHEEL`; PS/2 IntelliMouse and virtio-input
    `REL_WHEEL`).
  - **Tests:** `tests/test_terminal.py` (typed command, paging, wheel, exit),
    `tests/test_terminal_resize.py` (one grip drag, margin click, close
    button), `tests/test_window_resize_churn.py` (repeated resizes), and
    host suites for the slot table, the key mapping (libterm keys and
    modifiers), grid fit and the libterm binding.
  - **Open:** selection and clipboard (#434), tabs and font size (#435), a
    remote-shell master (#436). The pointer tests place the pointer with
    `GuestPointer`, which reads `/sys/gfx/pointer` back (#423).

## Applications and Language Support

- `.wap` packages cover WASM and native apps, services, and drivers. C, C++,
  Zig, Go, Rust, and AssemblyScript examples are supported through shared libc
  and runtime-specific libsys wrappers.
- libc formats with flags (`-`, `+`, space, `0`), `*` width and precision,
  integer and string precision, `%o` and `%f`; scans with `sscanf`/`fscanf`
  (scansets, `%n`, suppression); and has `stdin`/`stdout`/`stderr`, `fprintf`,
  `strtod`/`atof`, `strdup`, `strncasecmp`, `exit`/`abort`, `getenv`, a `system`
  that reports no command processor, and `assert.h`, `strings.h` and
  `inttypes.h`. A `FILE` opened with `fopen` buffers 64 KiB in its direction
  (`src/libc/src/stream.c`): reads, `fgetc`/`fgets`/`fscanf` and seeks inside
  the buffered window cost no FS request, small writes leave in one, and
  `exit()` flushes what is pending; the standard streams stay unbuffered, and
  `ungetc`, `fputc`/`putc` and `rewind` exist. C guests compile with `-mno-nontrapping-fptoint`, so an out-of-range
  float-to-int conversion traps; WARP also executes the saturating
  conversions (a sanctioned patch, `tests/test_trunc_sat.py`).
- A transfer-buffer overlay window is placed above the module's formal
  linear-memory size, which the mapper extends over it;
  libc's `malloc` resumes above any window `memory.grow` reports past its limit.
  Under WARP this commits the module's whole formal size, which a lazily
  touched module did not commit before.
- An app's link-time memory lives in its manifest's `[link]` section
  (`stack_size`/`initial_memory`/`max_memory`, bytes), read at configure time by
  `wasmos_add_wasm_c_app_target`; passing the old
  `STACK_SIZE`/`INITIAL_MEMORY`/`MAX_MEMORY` arguments is a configure error naming
  the manifest. So one file describes an app: what it needs from the kernel
  (`[resources]`) and how its own linear memory is laid out (`[link]`), each number
  next to the reason for it. All 59 modules were byte-identical in size across the
  migration, and `tests/test_link_memory_manifest.py` checks every manifest that
  declares `[link]` against what its module actually declares — 21 modules across
  C, Zig, AssemblyScript and Rust, all four of which read the section, so it is the
  single check that the four toolchains agree about what a manifest means. The
  section is in bytes in every language; `asc` takes pages, and the conversion is in
  one place where a non-page-multiple is an error rather than a silent round.
- The in-tree build compiles through the SDK drivers in **every** language: no WASM
  target invokes a compiler directly any more. The C helper calls `wasmos-clang`,
  the Zig helper `wasmos-zig`, the AssemblyScript helper `wasmos-asc`, and the Rust
  and Go examples `wasmos-rustc` and `wasmos-tinygo`; each helper passes only its
  sources, output and manifest. So the flags live in one place per language instead
  of two, and the copy the tree exercises is the one an outside developer gets.
  Parameters that duplicated the manifest are gone and are now configure errors:
  `EXPORT`, `STARTUP_SHIM`, `NO_BUILTIN` (C), `LIBC_SRC`/`INCLUDE_DIRS` (Zig),
  `ENTRY_NAME`/`INITIAL_MEMORY_PAGES` (AssemblyScript). Two mechanisms went with
  them: the `wasmos-tinygo.json.in` target template and the Rust shim-object rules.
  Verified against a pre-switch tree: 60 of 62 C modules, all 6 AssemblyScript
  modules and all 5 Zig modules byte-identical; Go moved 4 bytes and the two Rust
  modules ~20, the latter because they now take the driver's small shadow stack
  (`examples/rust/hello` moved its data from 1 MB to `0x2000`).
- It also links `crt1.o`, `libc.a` and `libsys.a` from the staged sysroot instead of
  recompiling libc into each of the ~59 modules, so there is one libc build and
  one link line rather than two that can drift. `llvm-ar` is therefore required to
  build anything. Only entry shims are still compiled per target (an entry symbol
  must be present whether or not anything references it, which an archive will not
  guarantee). One behavioural consequence: a symbol defined by both an application
  and libc is no longer a duplicate-symbol error — the application's definition
  silently wins.
- A staged SDK (`ninja -C out/<dir> wasmos-sdk`) repackages the C
  toolchain for use outside the repository: a relocatable sysroot with `crt1.o`,
  `libc.a` and `libsys.a`, and a `wasmos-clang` driver that supplies the triple,
  sysroot, wasm linker defaults and the `.wap` packaging step, so
  `wasmos-clang hello.c -o hello` produces a runnable package with no other flags.
  `wasmos-zig` does the same for Zig — staging the runtime shims flat so
  `@import("wasmos.zig")` resolves, always passing the mandatory 8 KiB shadow
  stack, and refusing to emit a module that fails the user-VA layout check — and
  `wasmos-asc` for AssemblyScript, staging the whole AS runtime flat beside the app
  because `asc` has no include path, with the coroutine transform and
  `--runtime stub` applied unconditionally; and `wasmos-rustc` for Rust, staging
  the binding as a sibling module and overriding rustc's 1 MB default shadow stack
  for the same layout reason as Zig. `examples/{c,zig,assemblyscript,rust}/sdk_hello`
  are built that way by every build and run in the guest by
  `tests/test_sdk_hello.py`, which checks console output, a real `argv[1]`, and an
  `open`/`read` that reaches the filesystem service over IPC; `tests/test_sdk_abi.py` asserts the module's import
  and export shape without booting. Stage 1 keeps LLVM's own
  `wasm32-unknown-unknown` target and puts the WASMOS knowledge in the driver,
  which reports `wasm32-unknown-wasmos`. The CMake integration
  (`share/cmake/WASMOS/WASMOSToolchain.cmake` plus a `Platform/WASMOS.cmake`)
  builds an out-of-tree project to a running `.wap`, and `wasmos-clang++` builds
  freestanding C++ (verified in the guest by hand, not yet in a battery). Not yet
  present: a wasm32 `libc++` (so no `<vector>`) and a native
  `wasm32-unknown-wasmos` LLVM triple. compiler-rt builtins are absent but measured
  to be needed only for `__int128` (eight symbols) — 64-bit arithmetic and float
  conversions are native wasm instructions — and `tests/test_sdk_arithmetic.py`
  pins that boundary in both directions. See `docs/toolchain.md`.
- Arguments travel as a list (each argument NUL-terminated) from the spawner
  through the process manager to the child, so an argument may hold spaces
  (#537). The shell, scripts, `sysinit.rc` and supervisor specs make text a
  list once through `wasmos_args_from_text` (`wasmos/args.h`, quotes and
  escapes); explorer passes a file path as one argument. C's `crt1` builds
  `argc`/`argv` from it (`wasmos_startup_argv`, `argv[0]` an empty program-name
  slot), and the Zig, Rust, Go and AssemblyScript shims split it at the NULs
  only; an argument cut by a buffer bound is dropped whole
  (`tests/unit/test_libc_startup_argv.c`, `test_libc_args.c`). Tools that still
  re-split `wasmos_startup_args`' joined text break a spaced argument (#545).
- The C wasm link no longer passes `--allow-undefined`. It was never needed — no
  module in the tree carries an undeclared import — and it turned a missing source
  file into a module that loads and traps at the call site instead of a link
  error.
- CLI path spawns retain transfer buffers until the matching PM response;
  foreground/background launches and broker handoff use the same ownership
  contract.
- Rust and Go shims use the transfer-buffer object ABI. Minimal WARP WASI
  compatibility includes `proc_exit` and `random_get`. `random_get` fills from
  the CPU's random-number instruction (RDRAND; RNDR under FEAT_RNG) and fails
  with `WASMOS_UNSUPPORTED` on a CPU without one, never with fake bytes (#646;
  `tests/test_random_get.py`).
- `examples/rust/tetris` is a graphical, double-buffered Rust game for the gfx
  compositor: it talks the GFX IPC directly (create window, alloc BGRA32 shared
  buffer, present), renders into an app-owned back buffer, and reads keyboard via
  the compositor event endpoint (WASD + space; the compositor now forwards
  `ascii | (scancode << 8)`, so arrow/function keys are delivered — whether the
  Tetris app itself reads the scancode byte is a separate app concern; arrow
  keys were previously unusable because only ASCII was forwarded). A start menu offers Single
  Player / Be Host / Join Session; single-player is fully functional. The
  two-player path streams a fixed board snapshot over net-stack TCP (client via
  the `net.h` connect helper, server via a hand-rolled listen/accept in
  `net_shim.c`), with line clears sending garbage rows. It is NOT auto-started by
  sysinit; spawn it from the CLI (`spawn /boot/apps/tetris`). Two system gaps it
  originally exposed are now fixed: keyboard focus arbitration (the CLI reports
  itself background and stops consuming keys while the compositor owns tty0), and
  the two-player host accept pairing (the host handshake is a non-blocking
  doorbell path and the QEMU commands pass `-cpu max` so WARP's `POPCNT`-based
  ring pow2 check no longer `#UD`s). A load bug to note: the overlay mapper
  places a mapped window just above currently-committed linear memory, so a large
  app-owned back buffer must be touched/committed before the surface is mapped or
  the window overlaps it (Tetris commits `BACK` before mapping).

## Current Gaps and Guardrails

- WARP still has a few hostcall refinements pending (SMP sync, overlay-window
  growth, PAT, irq.configure split), no working multithreaded WASM, and an
  internal shim used to access a vendored runtime pointer. Do not modify
  `libs/warp` directly.
- Complete PCI INTx polarity/trigger configuration before treating RX
  notifications as reliable push delivery.
- Networking Phase 2 (ARP/ICMP/UDP) and Phase 3 (TCP client connect/stream/close
  and server listen/accept/echo over rings) are validated end-to-end. Still
  pending: TCP timeout/retransmit hardening (`sys_check_timeouts` is only
  advanced from the idle loop), and the IPv6/multi-address/multi-instance and
  DMA fast-path phases.
- Maintain the boot entry contract, C ABI boundaries, and runtime-wrapper
  parity. Record meaningful future baseline changes here as concise subsystem
  updates; keep detailed design changes in `docs/architecture/`.
