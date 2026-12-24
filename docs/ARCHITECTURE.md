# Architecture Notes

This document is the architecture index and entry point for the repository.
Detailed design and implementation status now live in focused documents under
`docs/architecture/`.

## Documentation Status Labels

Architecture documents use the following labels immediately below their title:

- **Implemented reference**: describes behavior present in the source tree.
- **Mixed reference and proposal**: distinguishes existing mechanisms from
  explicitly labelled future work.
- **Design proposal**: describes an unimplemented design; it is not evidence of
  runtime behavior.

Implementation claims must name their source locations or validation path.
Future work must remain under a `Future Work`, `Deferred Work`, `Rollout Plan`,
or equivalent heading. Use `STATUS.md` for the concise current snapshot and
GitHub issues for unfinished work.

IMPORTANT: Keep this file and `README.md` up to date with every prompt execution
and code iteration, but do not use as a changelog.
IMPORTANT: Create a git commit after each prompt iteration.

Status snapshot has been moved to [STATUS.md](STATUS.md).

Transfer-buffer terminology note: the architectural abstraction is a generic
**transfer buffer**. It is used for file payloads, spawn payloads, broker
plans, packet data, and other bulk transfers; feature docs should describe the
generic transfer-buffer contract unless a filesystem-specific behavior is
actually meant.

Ring3 smoke validation note: `run-qemu-ring3-test` configures process-manager
test injection hooks so owner-deny marker checks (`wait`/`kill`/`status`/`spawn`)
remain deterministic in strict ring3 runs.
WARP runtime note: selecting the WARP backend implies the ring-3 execution
model; non-ring3 WARP is no longer a supported configuration mode. Ring-3 is the
standard execution model, not a configuration choice: do not add new non-ring3
execution paths, ring0-only code paths, or mode toggles. Remaining ring-0 native
services are to be moved onto the ring-3 native path, not extended in place.
Scheduler note: the thread-centric scheduler described in
`architecture/29-threadable-scheduler.md` is the only scheduler model.
The filename is retained for continuity, but it documents the current
in-kernel scheduler rather than an optional mode.

## Architecture Document Map

### Context and Goals
- [Goals](architecture/01-goals.md)
- [Current System Summary](architecture/02-current-system-summary.md)
- [Architectural Direction](architecture/03-architectural-direction.md)

### Boot and Hardware Setup
- [Boot and Handoff](architecture/04-boot-and-handoff.md)
- [x86_64 CPU Architecture](architecture/05-x86-cpu-architecture.md)
- [aarch64 Platform (QEMU `virt`)](architecture/38-aarch64-platform.md) - the
  second target: EL2-to-EL1 boot, the shared slot geometry under TTBR0/TTBR1,
  the GICv3 or GICv2 (ITS- or GICv2m-delivered MSIs), ECAM, ACPI devices plus the board table, the
  per-arch driver set, and what is still x86_64-only
- Architecture boundary: CPU- and platform-specific code lives in
  `src/kernel/arch/<arch>/` and `src/kernel/include/arch/<arch>/`, reached only
  through the selection headers `src/kernel/include/arch/*.h`, which key on the
  kernel's `WASMOS_ARCH_<ARCH>` define; neutral code never includes an arch
  directory. Per-architecture build and QEMU values live in `ARCHES`
  (`scripts/buildgen/toolchains.py`). Targets: x86_64, and aarch64 on QEMU
  `virt` (single core or SMP, both runtimes), which runs the same QEMU batteries; its open work carries
  the `arch:aarch64` issue label.
- [Memory Management](architecture/06-memory-management.md)
- [Scheduling and Preemption](architecture/07-scheduling-and-preemption.md)
- [Threading and Lifecycle](architecture/08-threading-and-lifecycle.md)

### Kernel Core
- [Process and IPC](architecture/09-process-and-ipc.md) - message-queue transport, select sets, futexes, name and class service registries, plus the vring transport: the core and the virtio device backend are implemented, the service↔service backend is proposed
- [Capability and Policy](architecture/10-capability-and-policy.md)
- [Ring3 Isolation and Separation](architecture/11-ring3-isolation-and-separation.md)
- [WARP Ring3 Implementation](architecture/31-warp-ring3-implementation.md) - ring-3 execution model, kernel trampolines, and remaining implementation guardrails
- [DMA Transfers](architecture/12-dma-transfers.md) - transient borrow-based DMA and the driver-owned pinned DMA region primitive (`region_alloc`) for virtqueue rings and other persistent device memory

### WASM Runtime
- [Runtime and Packaging](architecture/13-runtime-and-packaging.md) (WARP JIT/AOT, the
  primary runtime; wasm3, a compatibility tier that must pass the core batteries)
- [libsys and IPC Service Runtime](architecture/14-libsys-and-service-runtime.md)
- [Dynamic Libraries](architecture/41-dynamic-libraries.md) - implemented on WARP except `pkg install` of a library and `libtls.wlp`: loadable `dylink.0` libraries on WARP: `.wlp` library packages found by soname in `/boot/system/lib`, `/user/lib`, then the requester's directory, one linear memory and one funcref table per link set, imported globals bound by value, one shadow stack per module, one WARP instance per module over aliased linear-memory windows, load-time linking collected by the process manager without a synchronous read, `dlopen` from a client-owned buffer; native-backed libraries, whose wasm facade calls a native payload of the same package that runs on fibers and calls back by suspending; libraries in C/C++, consumers in every language; wasm3 refuses them
- [Toolchain and SDK](toolchain.md) - the staged SDK (`wasmos-clang` and the Zig, Rust, TinyGo, and AssemblyScript drivers): sysroot, crt1 and the libc archive (with the wasm service runtime), the linker and packaging defaults an application never has to state, and the ABI a compiled module must satisfy

### Drivers and Services
- [Drivers and Services](architecture/15-drivers-and-services.md) - drivers, services and their rules; the `supervisor` (units, restart policy, liveness, criticality, boot milestone); the startup chain and the orderly shutdown
- [Device Manager and Bus Enumeration](architecture/16-device-manager-and-bus-enumeration.md)
- [Device Lifecycle: Arrival, Removal and Hotplug](architecture/43-device-lifecycle.md) - proposed bus-agnostic device lifecycle: restart, retirement and non-refusable removal kept apart; device records named by a bus-derived identity and a device-manager generation that is never reused; publisher-only removal and the publisher-death sweep; the `DEVICE_GONE` exit reason no policy restarts; record events and a record listing; storage force-detach, input merge and Linux-style network-interface removal as consumers; `debug.hotplug`, PCIe native hotplug and USB as test vehicles
- [Volume Manager](architecture/37-volume-manager.md) - `volume` class abstracting a formatted raw disk and a formatted partition into one mountable thing; filesystem recognisers that identify a format without its driver resident, since a filesystem driver is spawned by the rule that needs the answer; mount rules matching what a volume IS rather than where it sits; and the volume as the owner of "this volume is in use", which fsck and mkfs both need
- [Partition Manager and Block Device Identity](architecture/36-partition-manager-and-block-identity.md) - descriptor-based block identity; a partition manager service that parses GPT and MBR tables and publishes each partition as a block device, proxying I/O with an LBA offset and a bounds clamp; mount policy itself belongs to volumes (see Volume Manager)
- [System Volumes and Search Paths](architecture/42-system-volumes-and-search-paths.md) - proposed split into a read-only ESP at `/boot` (loader, kernel, initfs), the WFS system volume `/wasmos` and an `/examples` volume; a per-process environment carried by spawn, with `PATH` resolved by one libc resolver and `LIB_PATH` for `.wlp` libraries
- [Console I/O and Character Device](architecture/17-console-io-and-character-device.md)
- [Filesystem Stack](architecture/18-filesystem-stack.md)
- [sysfs: the System Introspection Filesystem](architecture/40-sysfs.md) - pseudo-filesystem at `/sys` (no devfs): sysfs holds the names, the services that own the data register their subtrees and render each value when it is opened; symbolic links between subtrees, `/dev` as a link to the `null`/`zero`/`urandom`/`tty` nodes, owner-chosen tokens, entitlement per subtree, no blocking on either side, sweep on owner death and replay on sysfs restart, and a write path reserved in the protocol; writable leaves and part of hotplug are proposed
- [WFS Filesystem Format](WFS_WASMOS_FILE_SYSTEM.md) - the specification of the repository's own journaling, extent-based on-disk format: object records, extent trees, seeded metadata checksums, the write-ahead metadata journal and its replay, and the 32-bit host-call/IPC boundaries a 64-bit format meets in a wasm driver. What the driver implements today is in [Current Status](STATUS.md)
- [Virtual Terminal — I/O Multiplexer](architecture/19-virtual-terminal.md) - keyboard/serial input routing, slot mux, klog-to-vt-1; pseudo slots, whose screen is a master process such as the graphical terminal
- [Graphics, Framebuffer, and Compositor](architecture/20-graphics-framebuffer-and-compositor.md)
- [Virtual Input Testing via Virtio-Serial](architecture/21-virtual-input-testing-via-virtio-serial.md)
- [Networking via Virtio-Net and User-Space Stack](architecture/22-networking-virtio-net-and-stack.md)
- [Audio: PCM Playback Service and Sound Drivers](architecture/39-audio.md) - audio service and `pcm` driver class (virtio-snd and AC'97 implemented; Intel HDA and capture proposed), the midi service, and the media player: one canonical stream format, client-owned rings on both hops mapped by the consumer with `xfer_buffer_map_borrow`, the card as the clock, and driver restart without dropping client streams

### User Space
- [Script Engine](SCRIPT_ENGINE.md) - the shared engine behind boot scripts, CLI scripts, and `wamos-script`
- [CLI and User-Space Baseline](architecture/23-cli-and-user-space.md)
- [Environment Scopes and Inheritance](architecture/24-environment-scopes-and-inheritance.md)

### SMP
- [Symmetric Multi-Processing](architecture/28-smp.md)

### Scheduler
- [Threadable Scheduler Design](architecture/29-threadable-scheduler.md)
- [IPC Direct Switch](architecture/30-ipc-direct-switch.md) - unimplemented proposal; it conflicts with the futures model, and #199 tracks whether to reconcile or drop it

### User-Space Concurrency
- [Coroutines, Futures, and Promises](architecture/32-coroutines-futures-promises.md) - the shipped single-worker coroutine/future/promise runtime (stackful for native code, stackless for WASM guests; C, Rust, Zig, Go, and AssemblyScript bindings), which replaces synchronous IPC, plus two proposals: the M:N design and a green-thread mechanism (§52) that suspends WASM guests at the host-call boundary
- [Completion Ports](architecture/33-completion-ports.md) - proposed kernel-owned, bounded completion queues with notification doorbells; a batched completion source for the future/promise runtime and high-rate networking operations

### Kernel Building Blocks
- [Kernel Object Tables](architecture/35-kernel-object-tables.md) - the id-addressed, owner-scoped object table (`idtable_t`): the five obligations any table of id-referenced kernel objects owes its callers (grow on demand, never reuse a live id, never hand out a reserved one, bound each owner, release by owner), each of which has already cost a bug when written out by hand; and what the component deliberately leaves to its caller (locking, above all); the component lives in `src/shared` and serves guests too (the supervisor's unit table) through a per-image allocator hook

### Tooling and ABI
- [Kernel Lock Hierarchy](LOCK_HIERARCHY.md) - every kernel spinlock and the required acquisition order
- [Build System](BUILD_SYSTEM.md) - the Kconfig + Ninja build: `./configure` seeds a build directory's `.config` from a defconfig and generates `build.ninja` from per-directory `BUILD.py` manifests; manifests describe what a component builds, toolchain profiles in `scripts/buildgen/toolchains.py` own the flags of each target class (the place a new architecture is added), and `scripts/system/BUILD.py` assembles the ESP and defines the QEMU run and test targets
- [ABI IDL, Code Generation, and Error Model](architecture/34-abi-idl-and-error-model.md) - the single-source-of-truth IDL (`abi/*.yaml`) and the generators (`scripts/gen_abi_*.py`) for the WASM host-call, IPC opcode, and error-code surfaces across wasm3/WARP(JIT+AOT) and all language variants; Zircon/Mach-style layered error model with a generated domain registry

### Operations and Validation
- [Diagnostics and Status](architecture/25-diagnostics-status.md)
- [Repository Map and Validation Baseline](architecture/26-repo-map-and-validation.md)
- [Python QEMU Test Framework](architecture/27-python-test-framework.md)

## Update Rules
- Update the relevant feature document(s) in `docs/architecture/` when behavior
  changes.
- Record implementation/baseline snapshot updates in `docs/STATUS.md` instead of
  this index.
- Keep cross-document references consistent across `README.md`, `docs/STATUS.md`,
  architecture docs, and the GitHub issues they cite.
- Prefer appending concrete implementation notes over vague roadmap text.

## C++ Policy
- C++ is allowed for higher-level kernel subsystems, drivers, services, and apps.
- Keep boot/handoff, arch traps/interrupt paths, paging/MM primitives, and syscall/hostcall ABI boundaries in C/ASM.
- Enforce constrained C++ runtime usage for WASM modules:
  - `-fno-exceptions`
  - `-fno-rtti`
  - `-fno-threadsafe-statics`
  - `-fno-use-cxa-atexit`
- Maintain C ABI compatibility at subsystem boundaries with `extern "C"` declarations in shared headers.

## Shared Service/Driver Helpers
- `src/libsys` is split by runtime:
  - `src/libsys/wasm` for wasm-compiled apps/services/drivers (hostcall-backed C helpers).
  - `src/libsys/native` for native services/drivers (C exports plus Zig wrappers).
- Scope is intentionally narrow and explicit: common IPC wait/call patterns, IPC send-retry flow-control helpers, name pack/unpack helpers, buffer borrow/release helpers, filesystem path-read helpers, libc-style string/ctype adapters, and small shared primitives such as SHA-256.
- Keep `libsys` lightweight and dependency-free; it should reduce duplicated control-flow/error handling without hiding protocol behavior.
