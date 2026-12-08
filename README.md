<p align="center">
  <picture>
    <source srcset="wasmos_wordmark-light.webp" type="image/webp" media="(prefers-color-scheme: light)">
    <source srcset="wasmos_wordmark-dark.webp" type="image/webp" media="(prefers-color-scheme: dark)">
    <img src="wasmos_wordmark-light.svg" alt="WASMOS wordmark" width="520">
  </picture>
</p>

<p align="center">
  <picture>
    <source srcset="wasmo.webp" type="image/webp">
    <img src="wasmo.svg" alt="Wasmo the WASMOS mascot" width="180">
  </picture>
</p>

<p align="center"><strong>Small boot path. Small kernel. Large mascot and agent energy.</strong></p>

WASMOS is a minimal UEFI OS playground for x86_64 and aarch64 with a small
microkernel core and a WASM-first user-space stack, plus optional native
drivers for hardware paths that benefit from native execution. Both
architectures run under QEMU; on Apple Silicon the aarch64 build runs natively
through Hypervisor.framework.

Two WASM runtime backends are available (select at build time):
- **WARP** (default) — single-pass JIT compiler (BMW AG, Apache-2.0),
  near-native execution speed; x86_64 only for now. Its guests execute in ring 3 and are
  preempted like any other thread.
- **wasm3** — tree-walking interpreter, pure C, minimal footprint. Runs in the
  kernel, so a guest loop that makes no host call is not preempted; useful as a
  compact reference backend rather than for interactive workloads.
  WARP-loaded services, drivers, and utilities execute through the ring-3
  isolation path, with kernel-managed hostcall and linear-memory trampolines.

It is designed for experimentation, not production use.

For contributors and coding agents: read `AGENTS.md` before making changes.
It defines repository workflow and documentation/update conventions.

## Current Highlights
- 64-bit UEFI microkernel OS for `x86_64` and `aarch64` (QEMU `virt`: GICv3/ITS, PCIe, virtio devices) with deterministic boot handoff (`BOOTX64.EFI` / `BOOTAA64.EFI` -> `kernel.elf` + `initfs.img`).
- WASM-first userspace (`wasm3`) that runs apps, services, and drivers from multiple languages (C, Zig, Go, Rust, AssemblyScript), plus optional native drivers where hardware access needs it.
- Custom WASMOS-APP package format (`.wap`) for both WebAssembly and native app/service/driver payloads, including an 8-byte subsystem tag for runtime dispatch plus broker-registered executable handler plumbing for future non-`.wap` executable formats.
- Explicit microkernel primitives: paging, scheduler, IPC, process lifecycle, capabilities with binary policy enforcement (kill on violation), and full ring-3 isolation enabled by default.
- Kernel panic diagnostics with per-CPU backtraces that now resolve return addresses to in-kernel symbol names.
- Preemptive multitasking in the kernel scheduler with runtime validation coverage.
- Symmetric Multi-Processing (SMP, x86_64) with AP trampoline bring-up, per-CPU state (`cpu_local_t`), Kconfig-selectable interrupt controller (PIC/LAPIC/IOAPIC), and per-CPU ready queues with work stealing; gated by `WASMOS_SMP` Kconfig (requires IOAPIC mode, default off).
- Service-driven system bring-up (`init` -> `supervisor` -> `fs-manager`, `fs-tmpfs`/`fs-init`, `device-manager`; `init` -> `sysinit` once `/boot` is mounted) with discovery/registration and policy-driven driver spawning; start order is not a correctness property, since services await their peers by name.
- A user-space `supervisor` that restarts crashed services and drivers by per-unit policy (backoff, restart limits, liveness probes, criticality), reports a boot-complete milestone, and is driven from the shell with `svc`.
- Linux `udev`-like userspace device inventory and policy rules (`device-manager` + `pci-bus`/`acpi-bus`, with bootstrap/runtime rule roots) for deterministic driver bring-up.
- virtio drivers for block storage, networking, entropy, the kernel-log console, the GPU and keyboard/mouse input, with MSI-X interrupts (through the GICv3 ITS on aarch64).
- Networking stack: `virtio-net` transport driver plus a native lwIP `net-stack`
  service providing IPv4 UDP/TCP stream sockets, DHCP/static addressing, DNS
  resolution, and a verifying TLS 1.2 client (mbedTLS, full chain + hostname
  verification), with `curl`, `host`, and `ip` user-space tools.
- Directory-based mount namespace (`/init`, `/boot`, `/user`) through `fs-manager` VFS routing across initfs and FAT-backed filesystems.
- Buffer-borrow-based DMA support integrated across capability policy, runtime transport, and driver paths.
- End-to-end threading for ring-3 **native** workloads (create/join/detach/yield/exit syscalls), with a user-space reentrant mutex shared by the native and WASM runtimes. WASM guests get concurrency through coroutines and futures instead of threads.
- User-space coroutine/future/promise runtime across both runtimes (native stackful, WASM stackless) with caller-owned storage, cooperative scheduling, `then`/`race`/`all` combinators, and joins; it underpins the asynchronous networking stack.
- Full windowing and graphics stack: framebuffer and virtio-gpu display drivers, software compositor, shared-buffer rendering, input routing, window chrome (title bar, close/maximize/restore, drag-to-move, live resize), software cursor, popup menus, and a system menu bar with date/time display and per-app window lists; backed by a native Zig TTF `font-service` for text rendering.
- A graphical terminal: `terminal` opens a window hosting the ordinary shell on a vt pseudo slot, with a grid that follows the window's size and 500 lines of scrollback (Shift+Page Up/Down or the mouse wheel).
- It runs Doom: `doom` is doomgeneric built as a WASM app, drawing into a compositor window and playing Freedoom or the shareware episode (Kconfig picks the WAD pack) from a WFS volume (`/games`) the build fetches by pinned checksum. It plays with WASD to move and strafe, the arrows to turn, Space to fire, E to use and Shift to run; Alt+Enter toggles fullscreen.
- `libui` component toolkit — vtable-dispatched widget tree (panels, labels, buttons, checkboxes, text inputs, scroll views, list views, dropdowns, and menus) shared across WASM and native ring-3 apps.
- Practical interactive environment with VT/CLI, multi-TTY switching, and scriptable boot-time userspace workflows.
- Broker-oriented runtime direction: `.wap` remains the built-in executable container while future subsystems can claim extra executable formats through bounded matcher trees (for example extension, magic-prefix, or shebang-style probes).
- Path-based executable lookup now classifies valid `.wap` blobs first, can synchronously ask a broker-owned external format handler for a spawn plan, and can then launch a validated broker-returned `.wap` host path through the normal PM path flow.

<p align="center">
  <img src="wasmos-ui.png" alt="WASMOS graphical desktop and compositor" width="600">
</p>

<p align="center">
  <img src="wasmos-doom.png" alt="Doom (Freedoom: Phase 1) running as a WASM app in a WASMOS compositor window" width="600">
</p>

## Quick Start

### Requirements
- LLVM `clang` + `lld` (`ld.lld`, `lld-link`) and `llvm-objcopy`
- `ninja` 1.10+ and Python 3 with `kconfiglib` and `fonttools`
  (`python3 -m pip install kconfiglib fonttools`); the first build downloads the
  fonts it installs
- `qemu-system-x86_64` / `qemu-system-aarch64` and their EDK2 firmware (OVMF, AAVMF) for the run and test targets
- optional, per guest language: `zig`, `asc` (`npm install`), `rustc` with the
  `wasm32-unknown-unknown` target, `tinygo` + `wasm-opt`

macOS note:
- use Homebrew LLVM (`appleclang` is not sufficient for the UEFI target)
- install with: `brew install llvm lld qemu ninja`

### Configure

A build directory holds one configuration. Each defconfig in `configs/` selects
a WASM runtime and a CPU topology; `./configure` seeds the directory's `.config`
from it once, and that copy is authoritative afterwards:

```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig
```

Without a defconfig the shared base `configs/wasmos_defconfig` applies, and the
runtime takes the Kconfig default (WARP).

#### Choosing a WASM runtime

| defconfig                        | arch    | runtime | CPUs   |
|----------------------------------|---------|---------|--------|
| `x86_64_wasm3_single_defconfig`  | x86_64  | wasm3   | single |
| `x86_64_wasm3_smp_defconfig`     | x86_64  | wasm3   | SMP    |
| `x86_64_warp_single_defconfig`   | x86_64  | WARP    | single |
| `x86_64_warp_smp_defconfig`      | x86_64  | WARP    | SMP    |
| `aarch64_wasm3_single_defconfig` | aarch64 | wasm3   | single |
| `aarch64_wasm3_smp_defconfig`    | aarch64 | wasm3   | SMP    |
| `aarch64_warp_single_defconfig`  | aarch64 | WARP    | single |
| `aarch64_warp_smp_defconfig`     | aarch64 | WARP    | SMP    |

Give each configuration its own directory, so switching never means
reconfiguring:

```sh
./configure out/warp-smp  configs/x86_64_warp_smp_defconfig
./configure out/wasm3-smp configs/x86_64_wasm3_smp_defconfig
ninja -C out/warp-smp run-qemu-test
```

or via the helper, which derives the build directory from the config name:

```sh
scripts/run_config.sh x86_64_warp_smp run-qemu      # boot WARP + SMP to the CLI
scripts/run_config.sh x86_64_wasm3_smp              # boot + halt test, wasm3 + SMP
scripts/run_config.sh x86_64_wasm3_single kernel    # just build the kernel
```

Editing the configuration:
```sh
ninja -C out/warp-smp menuconfig                              # interactive editor
./configure out/warp-smp --set WASMOS_TRACE=y                 # one symbol
./configure out/warp-smp configs/x86_64_warp_smp_defconfig --reseed  # back to the defconfig
```

Every option is a Kconfig symbol (`Kconfig`); `docs/BUILD_SYSTEM.md` lists
them. The build regenerates itself after any change to `.config`, so a plain
`ninja` follows. If tool or firmware autodiscovery fails, pass the paths to
`configure`, e.g. `--clang=/path/to/llvm/bin/clang --ovmf-code=/path/to/OVMF_CODE.fd`.

### C++ Usage
- C++ is supported for higher-level kernel, driver, service, and app code.
- Low-level boot/arch/interrupt/memory-management and ABI boundary code stays C/ASM.
- WASM C++ modules are built with `-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit`.
- Keep kernel/syscall/hostcall interfaces C ABI stable (`extern "C"` at boundaries).
- Prefer "C with classes" style and explicit ownership; avoid hidden runtime-heavy patterns.

A WASM C++ module is a `guest()` call with `cxx=True` in its `BUILD.py`:
```python
wap = guest(b, "my_cpp_app", [b.src("my_app.cpp")], cxx=True)
install(b, "apps/my_cpp_app.wap", wap)
```

### Build
```sh
ninja -C out/warp-smp                  # kernel, loader, every module, ESP, disk images
ninja -C out/warp-smp kernel           # one piece: kernel, bootloader, modules, esp, wasmos-sdk
```

### Run
```sh
ninja -C out/warp-smp run-qemu         # serial console
ninja -C out/warp-smp run-qemu-ui      # with a display
ninja -C out/warp-smp run-qemu-debug   # paused for GDB on QEMU_GDB_PORT
```

### Test
```sh
ninja -C out/warp-smp run-kernel-unit-tests
ninja -C out/warp-smp run-qemu-test
ninja -C out/warp-smp run-qemu-cli-test
ninja -C out/warp-smp run-qemu-ring3-test
ninja -C out/warp-smp run-qemu-ring3-threading-test
```

### Developer Quality Targets
```sh
ninja -C out/warp-smp fmt        # format in-scope sources in place
ninja -C out/warp-smp fmt-check  # report formatting drift, no writes
ninja -C out/warp-smp lint       # clang-tidy + per-language checks
ninja -C out/warp-smp quality    # fmt then lint
```

Notes:
- `configure` discovers the toolchain and the targets pass the resolved
  `clang-format` / `clang-tidy` / `zig` / `gofmt` / `go` / `rustfmt` / `rustc` /
  `asc` / `black` / `ruff` paths to `scripts/quality.sh`. Each language is only
  required if it has in-scope sources.
- `lint` uses the build directory's `compile_commands.json`, which `configure`
  writes and every regeneration updates. `configure` also links it to the
  source root for CLion/clangd (`--ide-link` re-points it at another build
  directory); `.run/` holds shared CLion run configurations against
  `out/default`.
- Scope is limited to first-party sources under `src/`, `tests/`, `examples/`,
  and `scripts/` (edit `allowed_roots` in `scripts/quality.sh`); vendored trees
  under `libs/`, dot-folders, and `others/` are never touched.
- `asc` (AssemblyScript) usually comes from `npm install`.

Kernel panic address decoding:
```sh
python3 scripts/decode_kernel_panic.py --kernel out/warp-smp/kernel.elf /path/to/panic.log
```
It resolves `rip=` and `ret=` addresses against the kernel image with
`llvm-addr2line`, so panic logs can be mapped back to source locations without
embedding DWARF readers in the kernel.

Target summary:
- `run-qemu`: normal boot in QEMU
- `run-qemu-debug`: paused boot for GDB attach
- `run-qemu-test`: compile + boot + halt smoke
- `run-qemu-cli-test`: CLI integration suite
- `run-qemu-ring3-test`: strict ring-3 smoke path (includes PM owner-deny test-hook marker checks)
- `run-qemu-ring3-threading-test`: opt-in strict ring-3 threading smoke (ring3-threading spawn + ring3 thread `create`/`join`/`detach` syscall markers including detach-then-join deny + wait/kill wake marker)

The serial console (COM1 on x86_64, the PL011 on aarch64) is the terminal QEMU
runs in, owned by the `vt`. The kernel log goes to a virtio console port, which
the run targets capture in `<build-dir>/syslog.log`; on x86_64 `log.serial=com2`
in `kernel.cmdline` (an optional file on the ESP root) moves it to COM2.

## Startup Model
Boot sequence (high level):
1. `BOOTX64.EFI` / `BOOTAA64.EFI` loads `kernel.elf` and `initfs.img`
2. Kernel boots, initializes core subsystems, starts `init`
3. `init` starts the `supervisor`, which starts `fs-manager`, `fs-tmpfs` (the in-memory filesystem for `/`), `fs-init`, and `device-manager` as critical units
4. `device-manager` starts `pci-bus` and `acpi-bus`, consumes inventory, and applies policy rules to spawn drivers/services, handing the restartable ones to the supervisor
5. Storage drivers publish block devices; `fs-fat` mounts `/boot` (and optional `/user`), then runtime policy from `/boot/system/devmgr/rules` is loaded
6. Once fs-manager reports `/boot` mounted, `init` starts `sysinit` from it, which hands the configured services to the supervisor; the supervisor logs `boot complete` when every required one is up

Key policy/runtime notes:
- Driver matching is metadata-driven (`linker.metadata` in WASMOS-APP packages) and resolved through process-manager module metadata queries.
- `fs-manager` is the canonical VFS endpoint (`fs.vfs`) and routes `/init`, `/boot`, and `/user` mounts.
- `device-manager` rules are split between bootstrap (`/init/devmgr/rules`) and runtime override (`/boot/system/devmgr/rules`).

## Repository Layout
- `src/boot/`: UEFI bootloader
- `src/kernel/`: kernel core
- `src/drivers/`: drivers (WASM and native), grouped by device class (`block`, `fs`, `gpu`, `input`, `net`, `rtc`, `tty`, `char`)
- `src/services/`: services
- `src/utils/`: OS-provided utilities/tools
- `src/libc/`: shared user-space libc + shims
- `examples/`: sample/smoke apps
- `userfs/`: contents of the `/user` volume, built into a GPT disk image (`scripts/make_gpt_image.py`) and attached as a second drive in QEMU
- `scripts/initfs/devmgr/rules/`: bootstrap device-manager rules packaged into initfs at `/init/devmgr/rules`
- `scripts/system/devmgr/rules/`: runtime override rules copied to ESP at `/boot/system/devmgr/rules`
- `tests/`: QEMU-driven tests
- `scripts/`: build/test helpers
- `docs/`: architecture/design docs

## Documentation Index
- `docs/ARCHITECTURE.md`: architecture index
- `docs/BUILD_SYSTEM.md`: the Kconfig + Ninja build — build directories, configuration, the `BUILD.py` manifest API, artifacts, run/test targets, and how to add a component
- `docs/toolchain.md`: the `wasmos-clang` SDK — building a WASMOS application from plain C/C++ with no target triple, sysroot, linker flag or packaging step to state
- `docs/architecture/`: feature-level architecture docs
- `docs/architecture/38-aarch64-platform.md`: the aarch64 port on QEMU `virt` — boot, memory layout, GICv3/ITS, ECAM, ACPI devices, and what is still x86_64-only
- `docs/architecture/11-ring3-isolation-and-separation.md`: ring-3 isolation and kernel/user-space separation design
- `docs/architecture/08-threading-and-lifecycle.md`: threading design and rollout
- `docs/architecture/12-dma-transfers.md`: DMA transfer capability model, phased rollout plan, and validation gates
- `docs/architecture/20-graphics-framebuffer-and-compositor.md`: microkernel graphics stack design (framebuffer driver, shared-buffer IPC model, compositor ABI, and phased implementation plan)
- `docs/architecture/24-environment-scopes-and-inheritance.md`: environment scope model for CLI/scripts/processes, POSIX-like inheritance semantics, and `script` vs `source` behavior
- `docs/architecture/21-virtual-input-testing-via-virtio-serial.md`: testing-focused virtual input (mouse + keyboard) design over `virtio-serial`, including protocol, host bridge, and Python test harness integration
- `docs/architecture/22-networking-virtio-net-and-stack.md`: staged networking design for explicit QEMU NIC config, `virtio-net` transport driver, and user-space TCP/UDP stack service boundaries
- `docs/architecture/33-completion-ports.md`: proposed kernel-owned completion queues for batched asynchronous operation results
- GitHub issues: active and planned work (`docs/TASKS.md` maps the former task list to issue numbers)
- `AGENTS.md`: contributor/agent workflow and repository rules

## WASM Runtime Backends

Two backends are available, selected per build directory:

| Backend        | Pin with                             | Character                                          |
|----------------|--------------------------------------|----------------------------------------------------|
| WARP (default) | `configs/x86_64_warp_smp_defconfig`  | Single-pass JIT (x86_64 only), ring-3 guests, preemptible |
| wasm3          | `configs/x86_64_wasm3_smp_defconfig` | Tree-walking interpreter, in-kernel, not preempted |

To build and run with WARP:
```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig
ninja -C out/warp-smp run-qemu-test
```

## Running with Real Networking

When running with real networking, QEMU needs to be configured accordingly. The
`run-qemu*` targets take the `-netdev` backend from `WASMOS_QEMU_NETDEV` (default
`user,id=net0`), e.g. `WASMOS_QEMU_NETDEV=vmnet-shared,id=net0 ninja -C out/warp-smp run-qemu`. On macOS, you need to use the vmnet adapter
and specify the network interface name for the `-netdev vmnet-bridged` option. The interface name depends on your system
configuration.

On Linux, you need to use the `tap` adapter and specify the network interface name for the `-netdev tap` option. The
interface name depends on your system configuration.

| Goal                                                             | Value                                           | Notes                                              |
|------------------------------------------------------------------|-------------------------------------------------|----------------------------------------------------|
| Bridged networking on macOS (DHCP via router)                    | vmnet-bridged,id=net0,ifname=en0                | `en0`=Wi‑Fi, `en1`/`en5`=Ethernet — check ifconfig |
| macOS-managed NAT + its own DHCP (isolated subnet, has internet) | vmnet-shared,id=net0                            | no interface specification required                |
| Linux                                                            | tap,id=net0,ifname=tap0,script=no,downscript=no | `tap0` needs to be configured upfront              |
 
```sh
sudo qemu-system-x86_64 -m 512M -serial mon:stdio \
  -drive if=pflash,format=raw,readonly=on,file=/opt/homebrew/share/qemu/edk2-x86_64-code.fd \
  -nographic \
  -drive format=raw,file=fat:rw:out/warp-smp/esp \
  -drive format=raw,file=out/warp-smp/user.img \
  -netdev vmnet-bridged,id=net0,ifname=en0 \ # depends on your operating system
  -device virtio-net-pci,netdev=net0,id=nic0 \
  -device virtio-rng-pci
```

## Runtime Model (Brief)
- Process manager loads WASMOS-APP payloads
- Payloads can be WASM apps/services or native driver payloads
- Each process gets its own isolated runtime instance (interpreter or JIT module)

For the complete ABI/runtime contract and subsystem details, use the
architecture docs under `docs/architecture/`.
