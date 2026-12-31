## Architectural Direction

> **Documentation status: Mixed reference and proposal.** Existing kernel and
> service boundaries are reference material; lifecycle and allocation evolution
> are future-direction notes.

This document describes the intended structure and evolution of WASMOS: the
key design decisions, how subsystems are expected to grow, and the structural
invariants that all changes must preserve. It bridges between the goals
(`01-goals.md`) and the current implementation (`02-current-system-summary.md`).

---

### Microkernel Split

The kernel does scheduling, memory, IPC, interrupts, and capability enforcement.
Everything else belongs in user space. This split is not provisional — it is the
architectural contract that all other design decisions extend from.

**What the kernel will always own:**
- Physical frame allocation and virtual memory mapping primitives.
- Per-process page tables and address-space switching (CR3 on x86_64, TTBR0 on aarch64).
- IPC endpoint table and message routing.
- Interrupt and exception dispatch; IRQ routing to registered endpoints.
- Capability grant table and enforcement at every hostcall/syscall boundary.
- WASM runtime hosting (WARP) and native ELF loading via the WASMOS-APP hook.

**What the kernel will never own:**
- Device identification or driver matching policy.
- Filesystem mount policy or VFS routing semantics.
- Network protocol state or socket lifecycle.
- Display policy, window management, or surface composition.
- Service policy beyond PM-owned named and class-based endpoint registration.
- Process restart or supervisor policy.

The test for a proposed kernel addition: does it require kernel privilege to
implement correctly, and can it not be built from existing primitives in user
space? If the answer to either question is no, it belongs in user space. When in
doubt, start in user space and move to the kernel only when a concrete privilege
requirement surfaces.

---

### IPC Architecture

IPC is the system's primary integration mechanism. The fixed-layout message
(type, source, destination, request_id, arg0–arg3) is the transport primitive;
it is intentionally minimal. The direction for growth is:

**Bulk data through borrow handles, never through messages.**
Small control traffic stays in-message. Bulk payloads — file content, network
frames, pixel buffers — use the buffer-borrow model with explicit grant/release
semantics and typed borrow kinds. DMA extensions attach to borrow handles rather
than introducing a separate allocator. This keeps IPC messages fast and
composable regardless of payload size.

**Typed contracts in shared headers.**
Message types for each service are defined in one place (`wasmos_driver_abi.h`
and per-subsystem headers). Undocumented IPC coupling is not a supported design
pattern. If a component depends on a message type, that type is in a shared
header with documented argument layouts.

**Opcode space allocated by range.**
Current allocation:
- `0x100–0x1FF` chardev
- `0x200–0x2FF` proc/spawn/service registry; the compositor's `gfx` protocol
- `0x300–0x3FF` block
- `0x400–0x4FF` filesystem, fs-manager
- `0x500–0x5FF` serial
- `0x600–0x6FF` fbtext
- `0x700–0x7FF` VT
- `0x800–0x8FF` input/RTC/virtio-serial
- `0x900–0x9FF` device-manager
- `0xA00–0xAFF` network driver; the font service's protocol
- `0xB00–0xBFF` net-stack
- `0xC00–0xCFF` hrng
- `0xD00–0xDFF` pci-bus
- `0xE00–0xEFF` volume
- `0xF00–0xFFF` partition
- `0x1000–0x10FF` supervisor
- `0x1100–0x11FF` display
- `0x1200–0x12FF` keyring
- `0x1300–0x13FF` audio
- `0x1400–0x14FF` pcm
- `0x1500–0x15FF` midi
- `0x1600–0x16FF` filechooser
- `0x1700–0x17FF` workbench
- `0x1800–0x18FF` app registry
- `0x1900–0x19FF` sysfs
- `0xFF00` and up: kernel events

An opcode is interpreted by the endpoint that receives it, so the `gfx` and font
values may overlap others. The values are defined in `abi/opcodes.yaml`.

New subsystems claim the next free range; they do not scatter opcodes into
existing ranges.

**Single-endpoint event loops.**
Services use `libsys` intent-keyed request/reply tracking and type-dispatched
handlers on a single receiver endpoint. Multiple ad-hoc receive loops on the
same endpoint cause response stealing and are an anti-pattern. New services
should follow the `wasmos_sys_event_loop_t` pattern from the start.

**Notifications distinct from request/reply.**
The current model handles synchronous request/reply and fire-and-forget
notifications. Richer async primitives (readiness notification, edge-triggered
wakeup) are future work once the basic model is exercised across more subsystems.

---

### Privilege and Isolation Model

Ring3 execution is fully implemented. WASM guest code runs in ring 3 under
WARP. The privilege hierarchy is:

**CPL0 — kernel.** Scheduler, memory manager, interrupt handlers,
hostcall/syscall dispatch. Kernel code runs with full hardware access.

**CPL0 — native drivers and services (function-table ABI).** Native ELF drivers
and services (gfx-compositor, font-service, net-stack) run in kernel context through an explicit function-table ABI with validated arguments.
They are trusted-but-structured: same privilege level as the kernel, but invoked
only through declared entry points. Native is the escape hatch for hardware
access that WASM cannot express — not a general privileged-execution model.

**CPL3 — WASM services and drivers (WASM sandbox + capabilities).** WASM
processes execute in user space. Compiled code runs in ring 3 and WASM
semantics enforce memory safety. The capability system enforces hardware access. A WASM driver can hold
`io.port`, `irq.route`, and `dma.buffer` capabilities and perform real hardware
I/O while still being sandboxed at the language level.

**CPL3 — applications.** No I/O ports, no IRQ routing, no DMA. IPC only. The
WASMOS-APP `WASMOS_APP_FLAG_APP` kind is the weakest role in the system.

The direction for privilege evolution:
- Native drivers remain CPL0 for the foreseeable future.
- WASM services are the primary long-term execution environment. The security
  story is WASM sandbox + ring 3 + capability enforcement + IPC contract isolation.
- The kernel pager is still kernel-hosted. Moving pager policy toward user-space
  ownership is long-term future work after the basic ring3 model is fully
  exercised.
- IPC endpoint badging (scoped endpoint access so a driver can reach exactly one
  service, not all services) is the next planned hardening step.

---

### Capability and Security Architecture

Capabilities are the kernel's hardware-access enforcement boundary. The model:

- 20 kinds (`src/kernel/include/capability.h`): hardware access (`io.port`,
  `irq.route`, `mmio.map`, `dma.buffer`), `system.control`, and the kinds that gate
  service, inventory, and package-trust requests
  ([10-capability-and-policy.md](10-capability-and-policy.md)).
- Grants are per-context, assigned at spawn time by `device-manager`. Nothing is
  ambient or inherited.
- Enforcement is at every relevant entry point. `policy_authorize(context,
  action, arg0)` is the single kernel authorization path; new privileged
  operations add a check there rather than inline at the call site.
- Capability declarations are validated fail-closed at pack time by
  `make_wasmos_app`. Unknown capability names and invalid flags are pack errors,
  not runtime unknowns.

The direction for capability evolution:
- **IPC endpoint tokens.** Service-level allowlists so a driver can be granted
  access to exactly the `fs.vfs` endpoint without being able to reach other
  endpoints by guessing IDs.
- **Capability renegotiation.** A driver currently cannot acquire new capabilities
  after spawn. The planned model is that `device-manager` can revoke and reissue
  a capability profile on driver restart, preserving the deny-by-default property
  across restarts.

---

### Device Discovery and Driver Lifecycle

`device-manager` evaluates policy rules against device records and hands the
drivers they select to the supervisor. The intended direction is a full
MINIX-style device manager:

**Bus-agnostic discovery.**
PCI (done) and ACPI (done) publish normalized device records to
`device-manager`. USB and virtual providers follow the same contract. The
manager does not know about bus topology beyond what records carry; it evaluates
rules against records.

**Data-driven driver matching.**
Rules in `/init/devmgr/rules` (bootstrap, from initfs) and
`/wasmos/system/devmgr/rules` (runtime override, from FAT) select driver paths and
capability profiles from device records. No hardcoded spawn order in the manager.
The runtime rules replace the bootstrap tables when they load. The boot disk's
driver and the `/boot` mount are declared in the initfs rules only.

**Supervised lifecycle, one supervisor.**
Services and drivers are restartable without a reboot, and one user-space
service, the `supervisor`, owns "should be running -> is running" for all of
them. Launchers hand it units and keep their own policy: device-manager decides
which driver serves which device, sysinit reads its script; neither restarts
anything. The kernel and the process manager contribute mechanism only --
watched spawns, exit reasons, kill -- so restart policy stays out of the kernel
(see "Microkernel Split"). A restarted unit is a new process with a new
endpoint under the same name; clients rebind through name watches on hangup.
Endpoint identity is deliberately not preserved: the state a client held with
the old process is gone either way. Liveness is a probe the event loop answers
itself, so a hung loop is told apart from a busy one. A DMA-capable driver's
device is quiesced by the kernel at the driver's end -- bus mastering, MSI and
INTx off -- before its frames are recycled and before anyone hears of the
exit, so a replacement never finds it mastering into the dead instance's
memory ([Capability and Policy](10-capability-and-policy.md)).

**Dynamic mount policy.**
Filesystem mount assignments are rule outcomes, not compile-time constants. A
block-device rule specifies the mount alias; `fs-manager` routes accordingly.
CLI and tooling query `fs.vfs` for mount state rather than relying on fixed
device-manager mount indices.

**Unified block-device identity.**
Storage drivers publish `block:<driver>:<unit>` canonical IDs (`block:ata:0`,
`block:virtio-blk:8`), and device-manager derives a short SHA-256-based operational
ID from each. Rules and mount policy match normalized block, partition, and volume
records. The direction is an ID built from the parent address,
`block:<parent-address>:<unit>`. Examples of that form:
`block:pci:00:01.01:ata0`, `block:pci:00:04.00:nvme-ns1`, `block:usb:1-3.2:lun0`.

---

### Memory Management Direction

The kernel memory model evolves in three phases (details in
`docs/architecture/06-memory-management.md`):

**Phase 1 — intent-based allocation API.**
Replace all ad-hoc `pfa_alloc_pages_below(X)` calls with typed intent: `MM_ALLOC_STACK`,
`MM_ALLOC_PGTABLE`, `MM_ALLOC_DMA32`, `MM_ALLOC_GENERIC`. Only paths with a
genuine hardware constraint should request low physical zones.

**Phase 2 — decouple kernel-internal allocations from DMA32.**
Kernel stacks and page tables must not compete with device DMA for low memory.
This is the root cause of artificial exhaustion under high-spawn workloads.

**Phase 3 — kernel virtual reachability upgrade (done).**
A full physmap of RAM into kernel virtual space (#180) removes the physical
ceiling on what the kernel can reach; a map-on-demand `kmap` layer was
rejected.

**DMA specifically.**
The borrow-buffer DMA lifecycle (`dma_map_borrow`/`dma_sync_borrow`/
`dma_unmap_borrow`) is the stable driver-facing interface. Hardware IOMMU
(VT-d/AMD-Vi) is a future backend substitution: IOMMU domains replace the
current physical-window enforcement without changing the driver API. The driver
does not need to change when IOMMU is enabled.

---

### Runtime and Packaging Direction

**WARP is the WASM runtime**, compiling modules with its JIT or loading their
AOT binaries. The integration model is process-local instances whose linear memory
and runtime state the kernel owns. Runtime
instances are created and destroyed with processes; there is no shared runtime
state between processes.

**WASMOS-APP is the unit of deployment.** The format is intentionally simple and
self-describing: header, name, entry export, capability list, memory hints,
payload. The process manager can load any WASMOS-APP payload without external
metadata. Changes to the format are acceptable; self-description is the
invariant.

**Multi-language support is first-class.** The shim pattern (C, Zig, Go, Rust,
AssemblyScript all exporting `wasmos_main` through a language-native entry;
drivers and services export `initialize` or `async_initialize`) is the stable
contract. New language support follows the same pattern. The runtime
ABI is what the kernel sees; the language surface is what the developer sees.

**`make_wasmos_app` is fail-closed.** Unknown capability names, malformed
manifests, and invalid flags are pack errors. Capability correctness is enforced
at build time, not discovered at runtime.

---

### Graphics and Display Direction

The graphics architecture enforces strict layering:

- **Framebuffer driver** owns hardware and mode setting only. It maps pages,
  draws the text cells the vt sends it, and responds to mode-change IPC. It does not know
  about windows or surfaces.
- **gfx-compositor** owns all display policy: window layout, z-order, surface
  composition, input routing. It accesses hardware only through borrowed
  framebuffer handles and IPC — never directly.
- **IPC carries control; shared memory carries pixels.** The compositor writes
  into kernel-managed shared buffers and issues damage notification through IPC.
  Pixel data never flows through IPC messages.
- **font-service** owns all text rendering and glyph rasterization. No component
  embeds an independent font renderer.

The direction for the application programming model: apps manage content
surfaces and fetch queued events through `GFX_IPC_FETCH_EVENTS` after a
`GFX_IPC_EVENTS_PENDING` notification. `libui` provides
component-tree abstractions over the raw compositor IPC. Custom display paths
that bypass the compositor are not a supported pattern.

---

### Networking Direction

Networking follows the same microkernel split as every other hardware subsystem:

- **`virtio-net` driver** owns transport: PCI probe, virtqueue management,
  RX/TX, IRQ. No protocol logic, no socket semantics.
- **`net-stack` service** owns protocol state: ARP, IPv4, ICMP, UDP, TCP, DHCP,
  DNS, and a TLS client via lwIP. IPv6 is planned. No hardware access; communicates with the driver exclusively through
  IPC.
- **Clients use socket-style IPC** against the `net.stack` endpoint. The kernel
  has no knowledge of sockets.

The rollout is correctness-first: copy path for packet data and no offload.
Optimization (zero-copy RX via borrow-handle forwarding, the DMA fast path) and
multiple stack instances remain future work. See
`docs/architecture/22-networking-virtio-net-and-stack.md`.

---

### Threading Direction

In-kernel threading is implemented for single-core and optional SMP operation.
The threading model:
- Threads within one process share a context (`context_id`) and address space.
- Each thread has its own kernel stack and scheduler identity.
- Blocking IPC, join, and sleep block only the calling thread.

SMP is implemented behind `WASMOS_SMP`, including cross-CPU TLB shootdown. CPU
hotplug and NUMA-aware placement remain outside the current scheduler scope.

---

### Runtime Delegation Direction

The runtime direction is to stop treating WebAssembly as architecturally
special. `NATIVE` is the only execution environment that should remain built
into the kernel's direct user-space launch path; all other runtimes move toward
native ring-3 subsystem components. Shipped so far are the subsystem and
executable-format registry in the kernel (`subsystem_registry.c`,
`wasmos_exec_format.c`) and one broker, `wasmos_script_broker`, for shebang
scripts; WARP is built into the kernel.

The intended layering is:

- **PM owns process identity and privileged creation.** The kernel still owns
  policy enforcement, ownership, accounting, `wait`/`kill`, and ready-state
  semantics.
- **Subsystem brokers own format-specific interpretation.** A broker
  understands a subsystem tag plus any broker-registered executable formats
  (for example `.jar`, `.lua`, or shebang scripts), validates packages/files,
  and decides what execution environment should realise the workload.
- **Execution engines own guest runtime state.** `warp-host`,
  JVM hosts, Lua hosts, and similar binaries are normal native ring-3
  processes, not kernel runtime personalities.

The preferred realization model is one host process per guest workload. This
preserves isolation and keeps process semantics simple. Even when a guest is
realised through a host binary, that host is not a second logical process from
the user's perspective; it is how PM realises the child that already exists.
The child reports the broker's subsystem tag as its `runtime` and the host's
own tag as its `host` (`/sys/proc/<pid>/{runtime,host}`,
[Runtime and Packaging](13-runtime-and-packaging.md)).

---

### Structural Invariants

These properties are architectural anchors. Changes may break any interface
freely, but they must preserve these:

1. **The boot chain embeds no driver logic.** The UEFI loader (`BOOTX64.EFI` / `BOOTAA64.EFI`) loads files and
   fills `boot_info_t`. It does not start services or make policy decisions.
   `sysinit` turns the `sysinit.rc` script into submissions to the supervisor — it is not
   a second bootstrap coordinator, and it does not supervise.

2. **The kernel does not match drivers to devices.** `device-manager` owns
   that policy. The kernel knows about capabilities and endpoints; it does not
   know about PCI vendor IDs or device classes.

3. **IPC is the only integration path between components.** No shared global
   state across service boundaries, no function pointers exchanged outside the
   native-driver ABI, no implicit coupling through shared memory without
   explicit IPC coordination establishing ownership.

4. **Capability grants are declared at spawn, not discovered at runtime.** A
   driver's hardware access footprint is fully described by its capability
   profile. A driver cannot acquire new hardware capabilities after spawn
   without going through `device-manager`.

5. **Start order is not a correctness property.** A service registers and
   sends READY as soon as its own endpoint is live, awaits its dependencies by
   name or class instead of polling for them, and answers a request that needs
   a missing peer later rather than blocking on it. READY means "my endpoint is
   live", never "my dependencies are up". The only start precondition is that a
   module's image is reachable (`/wasmos` mounted before anything is read from
   it). Declared dependencies (`[deps]`) order shutdown and are checked for
   cycles at build time; they never gate a start, because gating starts on them
   turns every dependency edge back into a wait, and a cycle of waits is a
   deadlock.

6. **`run-qemu-test` is always green.** This is the single non-optional gate.
   Every change that touches boot or service startup passes this target before
   commit.
