## Current System Summary

> **Documentation status: Implemented reference.** Source locations identify
> the runtime baseline. Deferred work appears only in the final section.

WASMOS is a minimal UEFI-booting microkernel OS for x86_64 and aarch64 (QEMU
`virt`), hosting the WARP runtime (JIT and AOT) on both. The
aarch64 port is described in [38-aarch64-platform.md](38-aarch64-platform.md);
the kernel subsections below describe x86_64 and name aarch64's counterpart
where it differs. The system boots into a working user-space stack with an interactive
multi-tty shell, software compositor, PCI- and ACPI-driven driver loading, FAT,
WFS, and tmpfs filesystems, and a ring3 isolation baseline.

---

### Boot Flow

- `BOOTX64.EFI` (`BOOTAA64.EFI` on aarch64) loads `kernel.elf` and `initfs.img` from the ESP, collects the
  UEFI memory map, materializes bootstrap module entries, and exits boot
  services.
- The kernel performs a two-stage bootstrap: low `_start` builds a minimal
  page-table handoff and jumps to higher-half `_start_high`, which clears `.bss`
  and calls `kmain`.
- `kmain` initializes paging, physical memory, exceptions, the scheduler clock
  (PIT or LAPIC timer depending on `WASMOS_IRQ_MODE` on x86_64; the EL1 virtual
  timer on aarch64), the interrupt controller,
  IPC, and the process manager, then starts the first user-space process.
- The kernel's `init` process starts the process manager and `supervisor`.
  `supervisor` starts `fs-manager`, `fs-tmpfs`, `fs-init`, and `device-manager`
  as critical units; device-manager starts bus services and applies
  bootstrap/runtime driver rules.
- `init` loads `sysinit` from `/wasmos` once it is mounted; `sysinit` starts
  services and applications through its `.rc` script and submits the supervised
  ones to `supervisor`.

The early display path uses the kernel framebuffer (from UEFI GOP) for
pre-FAT diagnostics and panic rendering. The native framebuffer driver is loaded
from FAT by `device-manager` after storage is online, at which point it takes
over the text display. The `vt` service drains the shared console ring and sends
the text to it.

---

### Kernel Subsystems

**Paging**
x86_64 4-level paging with a higher-half kernel alias at `0xFFFFFFFF80000000`.
Per-process user CR3 roots with fault-driven mapping of process virtual regions,
guard pages, and stack canaries. User-root verification enforces low-slot
stripping and a constrained kernel transition footprint before CPL3 entry.
User mappings enforce W^X; out-of-slot and permission violations are denied.
The user-memory accessor (`mm_user_access`, with `mm_user_read`/`mm_user_write`
over it) checks a user range against the context's regions, pins the frames
behind it and reaches them through the physmap, so the kernel never
dereferences a user address and never switches roots to do so.
On aarch64 the same slot geometry sits under TTBR0 (per-process) and TTBR1 (the
shared kernel half, never switched), with the image window at
`0xFFFFFF8000000000` (`src/kernel/arch/aarch64/paging.c`). On both
architectures every RAM frame is mapped in the physmap at
`0xFFFFFF0000000000 + phys` (`physmap.h`).

**Physical Memory**
Frame allocator seeded from the UEFI memory map. Only hardware constraints
(DMA, transfer-buffer and block-buffer zones, linear-memory and JIT floors)
still bound physical addresses; intent-based allocation (Phase 1 of the doc 06
Migration Plan) is not built. Per-context memory regions, MM contexts, and capability state are
list-backed.
See `docs/architecture/06-memory-management.md`.

**Interrupts**
Three build-time interrupt controller modes selected via `WASMOS_IRQ_MODE`:
legacy 8259 PIC + PIT (mode 0), LAPIC timer with the 8259 delivering device IRQs
through LINT0 (mode 1), or LAPIC + I/O APIC with full ISA IRQ routing (mode 2,
default). All modes use the same
IDT layout (vectors 32–47 for IRQs, 0x80 for syscall) and the same IPC-based
IRQ route table. In LAPIC/IOAPIC modes the LAPIC timer fires at vector 32,
replacing the PIT; the I/O APIC is discovered via MADT and programs 16 ISA RTEs
(all initially masked) so drivers can receive interrupts through the existing
`irq_register()` / `irq_ack()` path. Exception stubs cover all standard x86
vectors. Unrecoverable user-mode faults terminate only the faulting process
(exit code -11); kernel-mode faults remain fatal with a framebuffer panic screen
showing exception registers, process identity, and crash metadata.
On aarch64 a GICv3 or a GICv2 delivers device interrupts as SPIs through the
same IRQ route table, the ITS delivers MSIs as LPIs (a GICv2m frame, on a GICv2 or a
GICv3 without an ITS, as SPIs), the EL1 virtual timer drives the
tick, and `vectors.S` takes exceptions; the fault report names `esr`, `far`
and `elr`.

**IPC Transport**
Fixed-layout 8-field messages (`type`, `source`, `destination`, `request_id`,
`arg0`–`arg3`). Bounded queues protected by spinlocks; endpoint lifecycle is
tied to process reaping. Small control traffic stays in-message; bulk payloads
use borrowed transfer buffers (the `xfer_buffer_*` registry) with explicit grant/release semantics and
DMA-mapping extensions.

**Scheduler**
Thread-centric, preemptive scheduling via IRQ0 (PIT or LAPIC timer). Optional
SMP uses per-CPU state and ready queues with work stealing. A ring3-safe timer
trampoline rewrites CPL3 frames (redirecting return RIP to the scheduler
trampoline and rewriting CS to kernel selector) so preemption re-enters ring0
cleanly before context switch. Separate kernel stacks per thread with TSS `rsp0`
updated on each dispatch (on aarch64 the per-CPU entry stack set by
`cpu_set_kernel_stack`; contexts resume through `ERET`). Both architectures
support SMP.

**Syscall Boundary**
`int 0x80` DPL3 gate (`SVC` from EL0 on aarch64, number in `x8`) with a minimal dispatcher: `nop`, `getpid`, `exit`,
`yield`, `wait`, `ipc_notify`, `ipc_call`, `notify_ready`, `exit_reason`, the
thread and mutex syscalls, and two WARP-internal entries (`warp_return`,
`warp_memory_helper`); the numbers are in `src/kernel/include/syscall.h`. Argument width
checks reject lossy truncation on all current 32-bit field arguments.

**Shared Memory**
Sharing is the transfer-buffer registry's job: a context acquires a buffer it
OWNS and lends it to a peer with an explicit borrow carrying READ and/or WRITE
rights (`xfer_buffer_acquire/borrow/map/release`). `xfer_buffer_map` returns a
process-local linear-memory offset from a managed tail window, and the mapping
IS the buffer's frames, so no write-back call exists or is
needed. There is no separate shared-memory registry.

**DMA**
Borrow-buffer DMA lifecycle (`dma_map_borrow`, `dma_sync_borrow`,
`dma_unmap_borrow`) with per-driver capability windows (physical range, byte
limit, direction). Storage path integration is complete (ATA attempts a
borrow-based DMA path for reads, falls back to PIO/copy on deny). Packet-side DMA for
networking is deferred to a later phase.
See `docs/architecture/12-dma-transfers.md`.

**Slab Allocator**
A fixed-size slab scaffold (`kalloc_small`/`kfree_small`) is available as an
optional kernel allocation path for incremental migration off ad-hoc static
patterns.

---

### Capabilities and Security Policy

A per-context resource capability registry tracks 20 kinds
(`CAPABILITY_KIND_COUNT`, `src/kernel/include/capability.h`). Four cover hardware
access (`io.port`, `irq.route`, `mmio.map`, `dma.buffer`); the others gate system
control, service registration, supervision, PCI configuration space, inventory,
package trust, and similar requests. The full list is in
[10-capability-and-policy.md](10-capability-and-policy.md).

Kernel enforces capability checks at every relevant hostcall/syscall entry.
WASMOS-APP metadata supports multi-capability grants per payload; `make_wasmos_app`
validates capability names and flags at pack time (fail-closed). IRQ routing
requires both `irq.route` capability and a per-app IRQ-line allowlist (default
deny). `policy_authorize(context, action, arg0)` centralizes privileged-operation
checks in one kernel path.

---

### Process Model and IPC

The process manager (`proc` endpoint) owns spawn, wait, kill, and status. Native
ELF payloads wrapped in WASMOS-APP with `WASMOS_APP_FLAG_NATIVE` and the driver or
service kind flag are loaded via a kernel function-table ABI. PM bookkeeping is list-backed with
on-demand growth — no fixed slot caps for apps, waits, or services.

A service registry (`register`/`lookup` over `proc`) provides endpoint
discovery. Services send `PROC_IPC_NOTIFY_READY` when initialization is
complete; synchronous spawn variants block the caller until the child signals
ready or a timeout expires.

`libsys` (WASM and native variants) provides intent-keyed request/reply
tracking and type-dispatched handlers for unsolicited traffic, giving services a
single-endpoint event loop without response-stealing or duplicated receive
patterns.

A live process is `READY`, `RUNNING`, or `BLOCKED`; an exited one is `ZOMBIE`
until it is reaped. `UNUSED`, `NEW`, `REAPING`, and `DEAD` are the table slot's
states outside that. Per-context
transfer-buffer borrow/release provides bulk data transfer across processes.

---

### Device Discovery and Driver Management

`device-manager` is the central service for hardware discovery and driver
lifecycle. It:
- starts `pci-bus` and consumes its PCI inventory before storage bootstrap
- starts `acpi-bus` for ACPI namespace device records (x86_64: serial, keyboard,
  mouse, RTC; aarch64: the PL011 console UART)
- drives storage bootstrap, then driver loading once `/wasmos` and `/boot` are
  mounted, via
  udev-style rules

`pci-bus` enumerates PCI config space in user space and publishes normalized
device records to `device-manager`.

**Rule system** — two policy roots in load order:
1. `/init/devmgr/rules/default.rules` — bootstrap policy from initfs
2. `/wasmos/system/devmgr/rules/default.rules` — runtime override policy from FAT

Rules use udev-style syntax (`SUBSYSTEM`, `ATTR{...}`, `ENV{MOUNT}`,
`ENV{FSTYPE}`, `ENV{RESTART}`, `RUN+=`). `SUBSYSTEM=="pci"` rules match by
class/subclass/prog_if/vendor/device and `SUBSYSTEM=="acpi"` rules by class or
hardware id; `block`, `partition`, and `volume` rules match normalized storage
records and assign mount paths; `SUBSYSTEM=="boot"` rules are unconditional.
Loading the runtime rules replaces the bootstrap tables. The runtime files carry no
rule for the boot disk's driver or the `/boot` mount, so those stay owned by the
initfs rules.

**Supervision.** `supervisor` starts and restarts the units launchers submit:
sysinit's services, device-manager's drivers with `ENV{RESTART}`, and
fs-manager's filesystem backends. Hotplug and device removal are proposals
(`docs/architecture/43-device-lifecycle.md`).

---

### Storage and Filesystem

- **`ata`** (x86_64) and **`virtio-blk`**: block drivers; each disk registers an
  instance of the `block` class. ATA reads attempt bus-master DMA, with automatic
  fallback to PIO/copy; ATA writes use PIO.
- **`partition-manager`** and **`volume-manager`**: publish a disk's partitions as
  `block` instances and recognize the filesystem on each disk or partition, so mount
  rules name a volume rather than a disk
  ([36](36-partition-manager-and-block-identity.md),
  [37](37-volume-manager.md)).
- **`fs-fat`**: FAT12/16/32 driver over a `block` instance; registers an
  `fs.backend` class instance. Supports open/read/seek/stat/readdir, multi-cluster chain traversal,
  LFN directory entries, file writes (overwrite, truncate, append, `O_CREAT`),
  file unlink with cluster-chain reclaim, and directory create/remove.
  Language shims (C libc, Rust, Zig, Go, AssemblyScript) expose matching write,
  append, unlink, mkdir, and rmdir helpers.
- **`fs-init`**: separate initfs backend (`fs.init`) that serves initfs entries
  as normal `open`/`read`/`readdir` file content, so bootstrap policy files
  under `/init` are file-backed rather than hardcoded.
- **`fs-tmpfs`** (the root filesystem and rule-placed mounts), **`fs-wfs`** (the
  journaled WFS format), and **`fs-sysfs`** (`/sys`): further backends
  ([18](18-filesystem-stack.md), [40](40-sysfs.md)).
- **`fs-manager`**: namespace router (`fs.vfs`) and owner of the mounts that rules
  declare with `ENV{FSTYPE}`. A tmpfs is mounted at `/`; `/boot` is the volume the
  system was loaded from; `/user` is a FAT volume chosen by its uuid. Client state is heap-backed
  with no fixed slot cap.

---

### Display, Graphics, and Input

- **Framebuffer driver** (native C): maps framebuffer pages from UEFI GOP into
  the driver process context. Exposes text-control IPC, capability/mode-query
  IPC, and constrained runtime mode switching (Bochs-VBE and ramfb variants;
  the UEFI variant switches modes only through a presenter). On a virtio GPU the
  UEFI variant serves the loader's scanout and `virtio_gpu` presents it and sets
  its mode.
- **VT service** (WASM): four fixed slots (`vt-0` to `vt-3`) with active-slot
  selection via `VT_IPC_SWITCH_TTY`, plus pseudo slots for terminal programs. Owns keyboard input routing end-to-end; supports raw and
  canonical line-discipline modes (Backspace, Ctrl+U, Ctrl+C, history via
  Up/Down). Renders a CSI/SGR subset per tty. Queries runtime framebuffer text
  geometry at startup and allocates per-tty cell storage dynamically. Writer
  registration and switch-generation tokens prevent stale-generation writes from
  rendering on a switched tty. `Ctrl+Shift+F1–F4` hotkeys switch directly to
  `vt-0`–`vt-3`. `vt-0` belongs to the compositor; `vt-1` is the system console,
  bound to serial by default, and also shows the kernel log, which the vt drains
  from the console ring it registers.
- **gfx-compositor** (native Zig): software compositor. Manages windows with
  per-window kernel-backed shared buffers, z-order composition, software cursor
  overlay, and window chrome (title bar, close, maximize/restore). Supports
  drag-to-move and corner resize. Queues typed events (focus, key, pointer,
  gesture, wheel, close request, resize, spaces) per client endpoint, announces them
  with `GFX_IPC_EVENTS_PENDING`, and hands them over on `GFX_IPC_FETCH_EVENTS`. Input
  subscriptions (keyboard, mouse) include runtime recovery for late-started
  drivers. Damaged regions are composited into an internal backbuffer before
  a single scanout copy, reducing visible flicker.
- **font-service** (native Zig): loads TTF fonts from `/wasmos/system/fonts/`,
  serves open/metrics/glyph-raster IPC with text-run measurement and
  client-buffer rasterization. Used by compositor for title-run caching and by
  `libui` for component text.
- **Keyboard driver** (WASM): PS/2 scan-code decoding (x86_64; on aarch64
  `virtio_input` speaks the same protocol); subscriber model
  (`KBD_IPC_SUBSCRIBE_REQ`/`KBD_IPC_KEY_NOTIFY`). Extended ANSI escape
  sequences for arrows and nav/edit keys.
- **Mouse driver** (WASM): PS/2 packet decoding (x86_64; `virtio_input` on
  aarch64); subscriber model
  (`MOUSE_IPC_SUBSCRIBE_REQ`/`MOUSE_IPC_MOVE_NOTIFY`).
- **RTC driver** (WASM): read/set time IPC; spawned by ACPI match rule. CMOS on
  x86_64; PL031 or UEFI runtime services on aarch64, all over one shared core.
- **Audio** (WASM): `ac97` and `virtio-snd` PCM drivers, the `audio` mixer service,
  and the `midi` service ([39-audio.md](39-audio.md)).

---

### CLI and User-Space Services

- **`cli`**: interactive shell receiving its VT endpoint from PM wiring. `sysinit`
  starts it on `vt-1`; the vt starts one for another slot when that slot is first
  used. Sends output through `VT_IPC_WRITE_REQ`. Built-in commands include `ls`,
  `cd`, `echo`, `tty`, `kmaps`, and `kmaps all`; `cat`, `ps`, and others are
  programs in `/wasmos/system/utils`. History navigation via Up/Down arrows.
- **`libui`** (WASM): component tree (`Panel`, `Row`, `Label`, `Button`,
  `Checkbox`, `TextInput`, `ScrollView`, `ListView`, `TreeView`, `Dropdown`,
  `MenuBar`, `MenuItem`, `Breadcrumb`, `Canvas`, `Slider`) with TTF text rendering via
  `font-service`, pointer focus, key-input editing, clipped viewport rendering,
  and drag scrolling. All component, text, and list-item storage is heap-backed.
- **`gfx-smoke`** app: manual compositor validation at `/wasmos/apps/gfx_smoke.wap`.
  Covers two concurrent windows, close-event teardown, and a `libui` component
  demo. `sysinit.rc` spawns it when it is installed.
- **`virtio-serial`** driver (WASM): the kernel-log port and named ports. Drives
  a virtio console (device IDs 0x1003/0x1043, vendor 0x1AF4) over the virtio 1.x
  transport, writes the kmsg ring to port 0, replayed from boot, and with
  MULTIPORT serves the console's named ports to guest clients under the service
  name `virtio-serial` (doc 21).
- **`virtio-net`** driver (WASM): PCI-matched virtio network driver
  (`src/drivers/net/virtio_net/`) with queue setup, IRQ-driven RX/TX, and an ARP
  smoke path.
- **`virtio-rng`** driver (WASM): PCI-matched virtio entropy driver
  (`src/drivers/char/virtio_rng/`); registers the `hrng` class.
- **Other services**: `keyring` (trusted package-signing keys), `logger` (kernel log
  to `/var/log/messages`), `appreg` (app registry), `workbench` (desktop shell),
  and `filechooser`.

---

### Ring3 Isolation

Ring3 execution is implemented and validated end-to-end:
- CPL3 entry via `iretq` with user CS/SS selectors; kernel resume via `iretq`
  for ring0 contexts (on aarch64, EL0 entry and kernel resume via `ERET`).
- Syscall `ipc_call` reply correlation survives out-of-order message arrival
  (bounded per-process pending queue) and authenticates reply source endpoint
  and owner context before accept.
- All CPL3 exception types are contained to the faulting process: `#PF`, `#GP`,
  `#UD`, `#DE`, `#DB`, `#OF`, `#NM`, `#SS`, `#AC`.
- Low-slot stripping enforced before CPL3 entry; user-root paging verifier checks
  allowed PML4 slots and constrained higher-half window footprint.
- Strict ring3 test target (`run-qemu-ring3-test`) exercises: syscall paths,
  IPC deny/allow, fault injection across exception types, preemption stress, PM
  owner-deny inject paths, and native ABI smoke.

See `docs/architecture/11-ring3-isolation-and-separation.md` for details and
remaining hardening work.

---

### Threading

In-kernel thread support is implemented for single-core and SMP configurations:
- `THREAD_CREATE`, `THREAD_EXIT`, `THREAD_JOIN`, `THREAD_DETACH`,
  `THREAD_YIELD`, and `GETTID` syscalls (`WASMOS_SYSCALL_*`). Sleeping is a host
  call, `sched_sleep_ms`.
- Per-thread kernel stacks; scheduler tracks thread identity separately from
  process identity.
- Blocking IPC operations block only the calling thread.
- `WASMOS_SMP` enables AP bring-up, per-CPU scheduler state, and work stealing.

See `docs/architecture/08-threading-and-lifecycle.md`.

---

### Networking

`virtio-net` is implemented through queue setup, IRQ-driven RX/TX, and an ARP
smoke path. `net-stack` is a functional native lwIP service: netif bring-up,
socket IPC, UDP and TCP (client + server), DHCP, DNS, and a verifying TLS 1.2
client are implemented. IPv6, multi-address, and multi-stack instances remain
planned; see `docs/architecture/22-networking-virtio-net-and-stack.md`.

---

### Known Deferred Items

- libc stdio update modes (`r+`/`w+`/`a+`, `src/libc/src/stream.c`) and non-ASCII
  LFN creation in `fs-fat`.
- Intermittent framebuffer prompt duplication artifact during rapid tty switching
  (not reproducible in recent runs; deferred until stable repro is available).
- Full IOMMU (VT-d/AMD-Vi) for DMA isolation (capability-window enforcement is
  the current substitute).
- Device hotplug.
- CPU hotplug and NUMA policy.
