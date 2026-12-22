## Repository Map and Validation

> **Documentation status: Implemented reference.**

This document describes the repository layout, build configuration, artifact
locations, and the validation targets used to gate changes.

---

### Repository Layout

```
wasmos/
├── src/
│   ├── boot/               UEFI bootloader (single .c file + BUILD.py)
│   ├── kernel/             Kernel: scheduler, IPC, memory, wasm3 hosting
│   │   ├── arch/x86_64/    CPU init, ISR stubs, context-switch, IRQ, syscall
│   │   ├── arch/aarch64/   EL1 entry, vectors, paging, GICv3/ITS + GICv2/v2m, timer, ECAM, PSCI
│   │   └── include/        All kernel headers (IPC, process, paging, wasm3, etc.)
│   ├── drivers/            Device drivers, grouped by the class they provide
│   │   │                   (a virtio driver sits with its class; installed
│   │   │                   names, system/drivers/*.wap, do not follow the tree)
│   │   ├── block/          ata, virtio_blk, partition (GPT partitions as block devices)
│   │   ├── char/           chardev, virtio_rng (hrng class), virtio_serial (kernel-log port)
│   │   ├── fs/             fat, wfs, tmpfs, init (initfs) filesystem drivers
│   │   ├── gpu/            framebuffer (FBTEXT server + UEFI GOP driver), bochs (VBE),
│   │   │                   ramfb (aarch64), virtio_gpu (display presenter)
│   │   ├── input/          keyboard, mouse (PS/2), virtio_input
│   │   ├── net/            virtio_net
│   │   ├── rtc/            core (shared rtc protocol), cmos, pl031, efi
│   │   ├── tty/            serial (shared UART core), uart16550, pl011
│   │   └── include/        Shared driver ABI headers
│   │       ├── wasmos_driver_abi.h   IPC opcode enums for all driver/service types
│   │       └── wasmos_native_driver.h Native ELF driver API
│   ├── services/           WASM user-space services
│   │   ├── acpi_bus/       ACPI bus enumerator service
│   │   ├── cli/            Interactive shell service
│   │   ├── device_manager/ Device manager + rule engine
│   │   ├── font_service/   Font rasterization service (native ELF)
│   │   ├── fs_manager/     VFS routing and mount manager
│   │   ├── gfx_compositor/ Graphics compositor (native ELF)
│   │   ├── net_stack/      lwIP network stack service (native ELF)
│   │   ├── pci_bus/        PCI bus enumerator service
│   │   ├── sysinit/        System initializer (reads sysinit.rc)
│   │   ├── vt/             Virtual terminal service
│   │   ├── wasmos_script/  Script runner service
│   │   └── wasmos_script_broker/ Script broker service
│   ├── libc/               User-space libc surface and language shims
│   │   ├── src/            C implementation (startup, stdio, stdlib, etc.)
│   │   ├── include/        Standard C headers + wasmos/api.h (WASM imports)
│   │   ├── go/             Go (TinyGo) shim (wasmos.go)
│   │   ├── rust/           Rust shim (wasmos.rs)
│   │   ├── zig/            Zig shim (wasmos.zig)
│   │   └── assemblyscript/ AssemblyScript shim (runtime.ts, wasmos.ts)
│   ├── libsys/             Higher-level system library
│   │   ├── wasm/           WASM-side libsys (IPC helpers, script runner)
│   │   │   └── include/wasmos/  libsys.h, libsys_string.h, sha256.h, rtc_ipc.h
│   │   └── native/         Native (Zig) libsys for native ELF components
│   ├── utils/              Small standalone utilities
│   │   ├── cat/            Concatenate/print files
│   │   ├── curl/           HTTP client
│   │   ├── date/           Date/time command
│   │   ├── explorer/       File explorer
│   │   ├── host/           DNS lookup tool
│   │   ├── ip/             Network interface/config tool
│   │   ├── ps/             Process listing
│   │   ├── sched_info/     Scheduler info tool
│   │   └── sysinfo/        System info tool
│   └── tools/              Host build tools
│       └── warp_aot/       WARP ahead-of-time compiler
├── examples/               Language example applications
│   ├── c/                  C hello-world
│   ├── rust/               Rust hello-world
│   ├── go/                 Go hello-world
│   ├── zig/                Zig hello-world
│   └── assemblyscript/     AssemblyScript hello-world
├── libs/                   Third-party dependencies (do not modify)
│   ├── wasm3/              wasm3 interpreter (git subtree)
│   ├── warp/               WARP single-pass JIT runtime (git subtree)
│   ├── stb/                stb_truetype for font rendering
│   ├── lwip/               lwIP TCP/IP stack
│   ├── mbedtls/            mbedTLS (TLS 1.2 client)
│   └── minilua/            Minimal Lua interpreter
├── scripts/                Build tooling and test scripts
│   ├── make_wasmos_app.c   WASMOS-APP packer tool source
│   ├── make_initfs.py      Initfs image builder
│   ├── initfs.<arch>.toml  Initfs manifest per architecture (bootstrap modules)
│   ├── initfs/             Initfs data files (device-manager rules)
│   ├── system/             Runtime ESP data (rules, fonts, sysinit.rc)
│   ├── startup.nsh         UEFI shell startup script
│   ├── qemu_test_framework.py  Shared QEMU session framework
│   ├── qemu_halt_test.py       Boot+halt smoke test
│   ├── qemu_ring3_halt_test.py Ring3 isolation marker test
│   ├── qemu_ring3_fault_storm_test.py Fault-storm liveness test
│   ├── qemu_ui_test.py         UI+serial smoke test
│   └── run_unittest_suite.py   unittest discovery runner
├── tests/                  Integration and regression tests
│   ├── unit/               Host-compiled C unit tests
│   │   ├── test_list.c     Chunked/linked list data structure tests
│   │   ├── test_device_manager_rules.c  Rule parser correctness tests
│   │   └── test_fs_manager_path.c       Path normalization tests
│   ├── test_boot_smoke.py      Kernel startup marker test
│   ├── test_cli.py             CLI command integration tests
│   ├── test_device_manager.py  Device manager spawn tests
│   ├── test_fs_open_smoke.py   Filesystem open path tests
│   ├── test_fs_write_smoke.py  Filesystem write path tests
│   ├── test_hello_*.py         Language example smoke tests (C/Rust/Go/Zig/AS)
│   ├── test_chardev_preempt.py Chardev under preemption test
│   ├── test_preempt_smoke.py   Scheduler preemption smoke test
│   ├── test_ipc_wakeup.py      IPC wakeup correctness test
│   ├── test_timer_tick.py      Timer interrupt test
│   ├── test_ring3_smoke_target.py Ring3 isolation/syscall smoke
│   ├── test_threading_ipc_stress.py Thread+IPC stress test
│   ├── test_irq_route_capability.py  IRQ capability enforcement test
│   ├── test_vt_cli_lockup.py   VT + CLI deadlock regression test
│   └── test_make_wasmos_app_capabilities.py  Packer capability validation
├── userfs/                 Content exposed to QEMU as secondary FAT drive
├── docs/                   Architecture documentation
│   ├── ARCHITECTURE.md     Index and entry point
│   ├── STATUS.md           Implementation snapshot
│   ├── TASKS.md            Former task list, mapped to issue numbers
│   └── architecture/       Per-topic doc files (01–33)
├── Kconfig                 Build configuration symbols (resolved by kconfiglib)
├── configs/                Defconfigs that seed a build directory's .config
├── configure               Build entry point (seeds .config, generates build.ninja)
├── BUILD.py                Top-level Ninja manifest; components carry their own BUILD.py
└── scripts/buildgen/       Ninja generator core and toolchain profiles
```

---

### Toolchain Requirements

| Tool         | Required | Notes                                                               |
|--------------|----------|---------------------------------------------------------------------|
| LLVM clang   | yes      | `clang` / `clang++`; AppleClang is rejected at configure            |
| LLVM lld     | yes      | `ld.lld` for kernel; `lld-link` for UEFI PE/COFF                    |
| llvm-objcopy | yes      | PE/COFF conversion for UEFI bootloader                              |
| Python 3     | yes      | Build scripts and all test runners                                  |
| tinygo       | optional | Required for Go example; skipped if missing                         |
| rustc        | optional | Required for Rust example; requires `wasm32-unknown-unknown` target |
| zig          | optional | Required for Zig example; skipped if missing                        |
| asc          | optional | AssemblyScript compiler; install via `npm i -g assemblyscript`      |

`./configure` locates clang with hints in `/opt/homebrew/opt/llvm/bin`,
`/usr/local/opt/llvm/bin`, etc. (`scripts/buildgen/toolchains.py`) and stores
the resolved paths in `out/<dir>/buildgen-tools.json`. Override:
`./configure out/<dir> --clang=/path/to/llvm/bin/clang`. AppleClang fails at
configure with a fatal error. The build itself needs `ninja` 1.10+ and a Python
with `kconfiglib`.

#### Build Target Triples

| Component        | Target triple            | Notes                                         |
|------------------|--------------------------|-----------------------------------------------|
| UEFI bootloader  | `x86_64-unknown-uefi`    | PE/COFF, `-fshort-wchar -mno-red-zone`        |
| Kernel + drivers | `x86_64-elf`             | Freestanding, `-mcmodel=kernel -mno-red-zone` |
| WASM modules     | `wasm32`                 | `-Oz -matomics -nostdlib`                     |
| Rust examples    | `wasm32-unknown-unknown` | via rustc                                     |
| Zig examples     | `wasm32-freestanding`    | via zig build-exe, `-mcpu generic+atomics`    |
| Go examples      | `wasm` (GOOS)            | via tinygo                                    |

---

### Primary Build Targets

The build is Kconfig + Ninja (`docs/BUILD_SYSTEM.md` §12). Every artifact,
including the ESP tree and the disk images, lands in the build directory:

```
./configure out/<dir> configs/<name>_defconfig   Configure (seeds out/<dir>/.config)
ninja -C out/<dir>                               Kernel, loader, modules, initfs, ESP, images
ninja -C out/<dir> bootloader                    Build BOOTX64.EFI (BOOTAA64.EFI on aarch64)
ninja -C out/<dir> kernel                        Build kernel.elf
ninja -C out/<dir> make_wasmos_app               Build .wap packer tool
ninja -C out/<dir> initfs.img                    Build initfs.img + initfs_config.bin
ninja -C out/<dir> modules / esp / images        Guest modules / ESP tree / disk images
ninja -C out/<dir> run-qemu                      Interactive QEMU boot (serial console)
ninja -C out/<dir> run-qemu-ui                   Interactive QEMU boot with a display
ninja -C out/<dir> run-qemu-debug                QEMU paused for GDB (QEMU_GDB_PORT, default 1234)
ninja -C out/<dir> menuconfig                    Edit out/<dir>/.config
```

`build.ninja` regenerates itself when `.config`, a Kconfig file or a `BUILD.py`
manifest changes. `./configure ... --reseed` replaces `.config` from the
defconfig; `--set SYMBOL=VALUE` overrides single symbols.

---

### Build Artifact Layout

After a full build, `out/<dir>/esp/` is the QEMU FAT partition image
(staged by `scripts/stage_esp.py` from the plan `scripts/system/BUILD.py`
writes):

```
out/<dir>/esp/
├── EFI/BOOT/BOOTX64.EFI   (BOOTAA64.EFI on aarch64)
├── kernel.elf
├── startup.nsh
├── initfs.img             (embedded by bootloader; not read by EFI shell)
├── apps/
│   ├── sysinit.wap
│   ├── cli.wap
│   ├── vt.wap
│   ├── chardevc.wap
│   ├── hello_c.wap        (if C examples enabled)
│   ├── hello_rust.wap     (if Rust enabled)
│   ├── hello_go.wap       (if Go/TinyGo enabled)
│   ├── hello_zig.wap      (if Zig enabled)
│   └── hello_as.wap       (if AssemblyScript enabled)
├── system/
│   ├── services/
│   │   ├── device_manager.wap
│   │   ├── pci_bus.wap
│   │   ├── acpi_bus.wap
│   │   ├── fs_manager.wap
│   │   ├── sysinit.wap
│   │   ├── cli.wap
│   │   ├── vt.wap
│   │   ├── gfxcomp.wap
│   │   └── fontsvc.wap
│   ├── drivers/
│   │   ├── ata.wap
│   │   └── fs_fat.wap
│   ├── fonts/
│   │   ├── roboto.ttf
│   │   ├── roboto_mono.ttf
│   │   └── roboto_serif.ttf
│   ├── devices/           (runtime device state, populated at boot)
│   └── devmgr/rules/default.rules  (copied from scripts/system/)
└── [smoke apps and test binaries as configured]
```

`out/<dir>/user.img` is a GPT disk image built from the repo `userfs/`
directory by `scripts/make_gpt_image.py`, exposed to the VM as the `/user`
mount point. `out/<dir>/wfs.img` and `out/<dir>/wfs_virtio.img` are WFS volumes
populated from `scripts/wfs/` by `mkfs_wfs`. Interactive `run-qemu*` sessions
boot copies under `out/<dir>/run/`, so the fixtures the tests expect stay
unmodified.

---

### Initfs Contents

`out/<dir>/initfs.img` is a flat binary embedded in kernel ELF as a data section.
Its manifest is `scripts/initfs.<arch>.toml`:

| Path in initfs                       | Bootstrap? | Module name       |
|--------------------------------------|------------|-------------------|
| `apps/chardev_client.wap`            | yes        | chardev_client    |
| `apps/init_smoke.wap`                | yes        | init_smoke        |
| `apps/native_call_min.wap`           | yes        | native-call-min   |
| `apps/native_call_smoke.wap`         | yes        | native-call-smoke |
| `system/services/pci_bus.wap`        | yes        | pci_bus           |
| `system/services/acpi_bus.wap`       | yes        | acpi_bus          |
| `system/drivers/ata.wap`             | yes        | ata               |
| `system/drivers/fs_fat.wap`          | yes        | fs_fat            |
| `system/drivers/fs_init.wap`         | yes        | fs-init           |
| `system/drivers/fbpci.wap`           | yes        | framebuffer_pci   |
| `system/services/fs_manager.wap`     | yes        | fs-manager        |
| `system/services/device_manager.wap` | yes        | device-manager    |
| `devmgr/rules/default.rules`         | data       | initfs rule file  |

Bootstrap modules (`flags = ["bootstrap"]`) are loaded by the bootloader into
the boot-info module table and are accessible before the FAT filesystem mounts.
Non-bootstrap modules are available via initfs listing after `fs-init` starts.

---

### Validation Targets

#### Pre-Commit Gate (required for runtime-affecting changes)

```
ninja -C out/<dir> run-qemu-test
```

Runs `scripts/qemu_halt_test.py`: boots QEMU, waits for the `wamos>` prompt,
sends `halt`. Passes when the prompt appears within 120 seconds
(`WASMOS_QEMU_TEST_TIMEOUT` raises the budget for slow TCG hosts).

#### Full CLI Integration Suite

```
ninja -C out/<dir> run-qemu-cli-test
```

Brings `out/<dir>/esp` and the disk images up to date, sets `WASMOS_QEMU_ISOLATE_ESP=1`, then
runs `scripts/run_unittest_suite.py --start-dir tests`. This discovers and
runs all `test_*.py` files in `tests/` as Python `unittest` cases, each
driving a `QemuSession` against the fresh ESP copy.

#### Host Kernel Unit Tests

```
ninja -C out/<dir> run-kernel-unit-tests
```

Compiles and runs the host-native test suites listed in `tests/unit/BUILD.py`,
in order, from the build directory, stopping at the first failure. A representative subset:

| Binary                                | Source file                              | Tests                             |
|---------------------------------------|------------------------------------------|-----------------------------------|
| `out/<dir>/test_list`                 | `tests/unit/test_list.c`                 | Chunked + linked list correctness |
| `out/<dir>/test_device_manager_rules` | `tests/unit/test_device_manager_rules.c` | Rule parser all four families     |
| `out/<dir>/test_fs_manager_path`      | `tests/unit/test_fs_manager_path.c`      | Path normalization edge cases     |

The full suite is much larger, covering `test_hashmap`,
`test_subsystem_registry`, `test_wasmos_exec_format`, `test_user_mutex`,
`test_libc_stdio`, `test_libc_stdlib`, `test_vring`, `test_ringbuf`,
`test_heap_native`, `test_net_socket`, `test_net_ifcfg`,
`test_service_class_registry`, `test_xfer_buffer_object`,
`test_kernel_sync_primitives`, `test_warp_driver_ring3_call_policy`, and the
native/WASM coroutine and IPC-future suites.

Built with `clang -std=c11 -Wall -Wextra -Werror`. No QEMU required.

#### Ring3 Isolation Gate

```
ninja -C out/<dir> strict-ring3
```

Runs `run-qemu-test` followed by `run-qemu-ring3-test`. The ring3 test
configures a wasm3 tree at `out/<dir>/ring3` (`configure --reseed` from
`configs/wasmos_defconfig` with `--set WASMOS_RING3_SMOKE=y` and
`--set WASMOS_PM_TEST_HOOKS=y`) and runs its marker check there. The ring3 test asserts ~30 serial markers covering ABI correctness,
syscall enforcement, IPC ownership, fault isolation, and shared-memory
permission checks. See `25-diagnostics-status.md` for the full marker list.

#### Fault Storm Liveness

```
ninja -C out/<dir> run-qemu-ring3-fault-storm-test
```

Configures a wasm3 test tree at `out/<dir>/ring3-fault-storm` the same way and
runs `scripts/qemu_ring3_fault_storm_test.py` there with up to 3 retry attempts.
Asserts scheduler liveness under sustained concurrent fault load and checks
that no forbidden error markers appear.

#### FAT Image Interop (skips without a formatter)

```
ninja -C out/<dir> run-fat-image-tests
```

Builds FAT16, FAT16+LFN and FAT32 volumes with the platform's own formatter
(`mkfs.vfat` on Linux, `newfs_msdos` on macOS), drives `fs_fat` over each to
mount, read and modify it, then checks the result two ways: `fsck.vfat` /
`fsck_msdos`, and mounting the modified image on the host to confirm the
entries the driver created are visible to the operating system.

This exists because every other FAT test writes its own BPB and can therefore
only confirm the driver agrees with this repository's reading of the
specification. Exit status is not the signal — `fsck -n` reports a fault and
still exits 0 — so `scripts/run_fat_image_test.sh` judges the report text.
Exits 77 and is treated as a pass when no formatter is installed.

#### Bochs Portability Check (manual, not a gate)

```
ninja -C out/<dir> run-bochs-test    # boot to the CLI prompt, then stop
ninja -C out/<dir> run-bochs         # interactive, COM1 on the terminal
ninja -C out/<dir> run-bochs-ui      # interactive, SDL2 display window
```

Boots the tree's ESP under Bochs instead of QEMU, with the tree's CPU count and
memory. `scripts/run_bochs.sh` does the work and
can be run directly (`--help`). `run-bochs-test` exits 0 once `WAMOS CLI`
appears on the serial console. In `run-bochs` and `run-bochs-ui`, COM1 is
served on a loopback socket that the script connects the terminal to: Ctrl-C
and Ctrl-Z reach the guest, and Ctrl-] ends the session, as does a guest
poweroff (Bochs exits on an ACPI soft-off). The targets
run on x86_64 WARP trees only: on aarch64 they report that Bochs emulates x86
only, and on a wasm3 tree that it cannot boot there. wasm3 never preempts a
guest ([Ring-3 Isolation](11-ring3-isolation-and-separation.md)), so
acpi-bus's AML evaluation holds its CPU until it ends, and interpreted inside
an interpreted machine that is longer than init waits for `/boot`.

Bochs is not vendored. On first use the script fetches the commit named by
`WASMOS_BOCHS_COMMIT` from `WASMOS_BOCHS_REPO` (Kconfig, menu "Emulation
(Bochs)") into `.cache/bochs`, and builds it there, shared by every build
directory; the OVMF and VGA BIOS images it boots come from the same checkout.
The commit hash names the content, so a pin needs no checksum, and overriding
it (`./configure out/<dir> --set WASMOS_BOCHS_COMMIT=<sha>`) builds that commit
beside the others. SMP is a compile-time option in Bochs, so each commit and
CPU count is its own build; a build is redone when the configure flags or the
presence of SDL2 change. `run-bochs-ui` needs SDL2 on the host when Bochs is
built.

It is a second x86 implementation, not a faster or more deterministic one:
every CPU is interpreted round-robin on a single host thread, so more CPUs
divide one interpreter's throughput. One CPU reaches the prompt in roughly
130 s and four in roughly 300 s. Run it to find assumptions that hold only on
QEMU; do not run it in a loop.

Unlike QEMU's synthesized FAT, the ESP here is a real FAT16 volume in an MBR
partition (`<dir>/bochs/esp.img`), which is what makes on-disk filesystem
geometry observable — `WASMOS_BOCHS_IMG_MB` and `WASMOS_BOCHS_CLUSTER_SECTORS`
vary it deliberately. The partition is required: `/boot` is the volume on the
partition the firmware booted from (`37-volume-manager.md`), and a whole-disk
FAT gives the firmware no partition to report. FAT16 is required because
`fs_fat` detects FAT32 but serves no FAT-table access on it (`fat_geom.c`).
The image is rebuilt from the ESP tree on every run, so guest writes to it
last one session.

---

### Validation Constraints

**Tests must not run in parallel.** The targets of one build directory share
its `out/<dir>/esp` artifacts.
Running `run-qemu-test` and `run-qemu-cli-test` concurrently causes FAT
write conflicts and flaky failures. Always run one at a time.

**Documentation-only changes** (comments, docs, formatting, renames with no
semantic change) do not require QEMU test execution per the testing policy in
`AGENTS.md`.

**Source-text assertions are forbidden** in test files. Tests must verify
runtime behavior (outputs, state transitions, serial markers, exit codes),
not the presence of specific words or lines in source files.
