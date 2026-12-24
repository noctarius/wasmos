## Repository Map and Validation

> **Documentation status: Implemented reference.** Everything described here is
> implemented. The directory and file lists are abridged where they say so.

This document describes the repository layout, build configuration, artifact
locations, and the validation targets used to gate changes.

---

### Repository Layout

```
wasmos/
├── src/
│   ├── boot/               UEFI bootloader (boot.c, its headers, BUILD.py)
│   ├── kernel/             Kernel: scheduler, IPC, memory, process manager
│   │   ├── warp/           WARP hosting: host calls, ring-3 trampolines, compat headers
│   │   ├── wasm3/          wasm3 hosting: host calls, traps
│   │   ├── xfer_buffer/    Transfer buffers
│   │   ├── crypto/         The kernel's mbedTLS configuration (RSA package signatures)
│   │   ├── arch/x86_64/    CPU init, ISR stubs, context-switch, IRQ, syscall
│   │   ├── arch/aarch64/   EL1 entry, vectors, paging, GICv3/ITS + GICv2/v2m, timer, ECAM, PSCI
│   │   └── include/        Kernel headers (IPC, process, paging, etc.)
│   ├── drivers/            Device drivers, grouped by the class they provide
│   │   │                   (a virtio driver sits with its class; installed
│   │   │                   names, system/drivers/*.wap, do not follow the tree)
│   │   ├── block/          ata, virtio_blk, partition (GPT partitions as block devices)
│   │   ├── char/           chardev, virtio_rng (hrng class), virtio_serial (kernel-log port)
│   │   ├── fs/             fat, wfs, tmpfs, sysfs, init (initfs) filesystem drivers
│   │   ├── gpu/            framebuffer (FBTEXT server + UEFI GOP driver), bochs (VBE),
│   │   │                   ramfb (aarch64), virtio_gpu (display presenter)
│   │   ├── input/          keyboard, mouse (PS/2), virtio_input
│   │   ├── net/            virtio_net
│   │   ├── rtc/            core (shared rtc protocol), cmos, pl031, efi
│   │   ├── sound/          ac97, virtio_snd (pcm_server.zig: shared pcm protocol)
│   │   ├── tty/            serial (shared UART core), uart16550, pl011
│   │   └── include/        Shared driver ABI headers
│   │       ├── wasmos_driver_abi.h   IPC opcode enums for all driver/service types
│   │       └── wasmos_native_driver.h Native ELF driver API
│   ├── services/           User-space services (WASM unless marked native ELF)
│   │   ├── acpi_bus/       ACPI bus enumerator service
│   │   ├── appreg/         App registry
│   │   ├── audio/          Audio mixer service
│   │   ├── cli/            Interactive shell service
│   │   ├── device_manager/ Device manager + rule engine
│   │   ├── filechooser/    File open/save dialog service
│   │   ├── font_service/   Font rasterization service (native ELF)
│   │   ├── fs_manager/     VFS routing and mount manager
│   │   ├── gfx_compositor/ Graphics compositor (native ELF)
│   │   ├── keyring/        Trusted package-signing keys
│   │   ├── logger/         Kernel log to /var/log/messages
│   │   ├── midi/           General MIDI playback service
│   │   ├── net_stack/      lwIP network stack service (native ELF)
│   │   ├── pci_bus/        PCI bus enumerator service
│   │   ├── supervisor/     Spawns, watches and restarts service units
│   │   ├── sysinit/        System initializer (reads sysinit.rc)
│   │   ├── volume_manager/ Mounts volumes
│   │   ├── vt/             Virtual terminal service
│   │   ├── wasmos_script/  Host program for `#!wamos-script` files
│   │   ├── wasmos_script_broker/ Maps a `#!` file to its host program
│   │   └── workbench/      Desktop shell
│   ├── libc/               User-space libc surface and language shims
│   │   ├── src/            C implementation (startup, stdio, stdlib, etc.)
│   │   ├── include/        Standard C headers + wasmos/api.h (WASM imports)
│   │   ├── go/             Go (TinyGo) shim (wasmos.go)
│   │   ├── rust/           Rust shim (wasmos.rs)
│   │   ├── zig/            Zig shim (wasmos.zig)
│   │   └── assemblyscript/ AssemblyScript shim (runtime.ts, wasmos.ts)
│   ├── libsys/             Higher-level system library
│   │   ├── wasm/           WASM-side libsys (IPC helpers, event loop, coroutines)
│   │   │   └── include/wasmos/  libsys.h and the per-service client headers
│   │   └── native/         Native (Zig) libsys for native ELF components
│   ├── libui/              Window and widget library for apps
│   ├── libvg/              Vector-graphics library
│   ├── libcbor/            TinyCBOR as a guest library, with its reader and writer
│   ├── libaudiocodec/      Audio file decoding
│   ├── shared/             Code shared by the kernel, services and host tools
│   │                       (lists, id table, container allocation)
│   ├── utils/              Tools installed in /boot/system/utils
│   │   ├── cat, ln, mkdir, date, curl, svc, pkg, trust, apps
│   │   ├── ps, dmesg, lsipc, lsof, sched_info, sysinfo
│   │   ├── blkinfo, volinfo, partprobe, mount, umount, mkfs_wfs, fsck_wfs
│   │   ├── ip, host        Network configuration, DNS lookup
│   │   ├── play, player    Audio playback, command line and graphical
│   │   └── explorer, terminal  Graphical file manager and terminal
│   └── tools/              Host build tools
│       ├── mkfs_wfs/       WFS formatter for the disk images
│       └── warp_aot/       WARP ahead-of-time compiler
├── abi/                    IDL for host calls, opcodes, errors and constants, and the
│                           generated bindings (abi/generated/)
├── examples/               Example applications and test probes
│   ├── c/                  hello, doom, and one directory per test probe
│   ├── rust/               hello, tetris
│   ├── go/                 hello
│   ├── zig/                hello, calculator
│   └── assemblyscript/     hello, minesweeper
├── libs/                   Third-party dependencies (do not modify, except the
│                           patches in SANCTIONED_PATCHES.md; list abridged)
│   ├── wasm3/              wasm3 interpreter (git subtree)
│   ├── warp/               WARP single-pass JIT runtime (git subtree)
│   ├── stb/                stb_truetype for font rendering
│   ├── lwip/               lwIP TCP/IP stack
│   ├── mbedtls/            mbedTLS (TLS 1.2 client)
│   ├── uacpi/              ACPI/AML interpreter (acpi-bus)
│   ├── monocypher/         Ed25519
│   ├── tinycbor/, nanosvg/ App manifest CBOR, SVG icons
│   ├── dr_libs/, tinysoundfont/, nuked-opl3/  Audio decoding and synthesis
│   ├── openlibm/           libm
│   ├── doomgeneric/, chocolate-doom/  The doom example
│   └── minilua/            Minimal Lua interpreter
├── scripts/                Build tooling and test scripts (abridged)
│   ├── buildgen/           Ninja generator core and toolchain profiles
│   ├── sdk/                The SDK's compiler drivers
│   ├── gen_abi_*.py        Generators for abi/generated/
│   ├── make_wasmos_app.c   WASMOS-APP packer tool source
│   ├── make_initfs.py      Initfs image builder
│   ├── initfs.<arch>.toml  Initfs manifest per architecture (bootstrap modules)
│   ├── initfs/             Initfs data files (device-manager rules)
│   ├── system/             Runtime ESP data (rules, keymaps, sysinit.rc)
│   ├── startup.nsh         UEFI shell startup script
│   ├── qemu_test_framework.py  Shared QEMU session framework
│   ├── qemu_halt_test.py       Boot+halt smoke test
│   ├── qemu_ring3_halt_test.py Ring3 isolation marker test
│   ├── qemu_ring3_fault_storm_test.py Fault-storm liveness test
│   ├── qemu_ui_test.py         UI+serial smoke test
│   ├── qemu_bringup_test.py    Boot until a kernel marker
│   ├── qemu_sched_stress_test.py SMP scheduler stress test
│   ├── run_bochs.sh            Boot under Bochs
│   ├── run_unittest_suite.py   unittest runner, whole suite or one battery
│   └── ci_battery_handoff.py   Runs a battery from a tree built on another host
├── tests/                  Integration and regression tests (abridged)
│   ├── batteries.json      Partition of the suite into CI batteries
│   ├── unit/               Host-compiled unit tests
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
├── userfs/                 Content of user.img, mounted at /user
├── docs/                   Architecture documentation
│   ├── ARCHITECTURE.md     Index and entry point
│   ├── STATUS.md           Implementation snapshot
│   ├── TASKS.md            Former task list, mapped to issue numbers
│   └── architecture/       Per-topic doc files
├── skills/                 Task playbooks for contributors and agents
├── tools/                  clang-tidy plugin, AssemblyScript coroutine transform
├── Kconfig                 Build configuration symbols (resolved by kconfiglib)
├── configs/                Defconfigs that seed a build directory's .config
├── configure               Build entry point (seeds .config, generates build.ninja)
└── BUILD.py                Top-level Ninja manifest; components carry their own BUILD.py
```

---

### Toolchain Requirements

| Tool         | Required | Notes                                                               |
|--------------|----------|---------------------------------------------------------------------|
| LLVM clang   | yes      | `clang` / `clang++`, 19 or newer; AppleClang is rejected at configure |
| LLVM lld     | yes      | `ld.lld` for kernel; `lld-link` for UEFI PE/COFF                    |
| llvm-objcopy, llvm-nm, llvm-ar | yes | Kernel blobs, kallsyms, archives                       |
| Python 3     | yes      | Build scripts and all test runners; with `kconfiglib` and `fonttools` |
| zig          | yes      | 0.17.x; the compositor, the font service, several drivers and utilities |
| asc          | yes      | AssemblyScript compiler (`date`, `sched_info`); from `npm install` in the tree or `npm i -g assemblyscript` |
| tinygo       | optional | Go examples; skipped if missing                                     |
| rustc        | optional | Rust examples; requires the `wasm32-unknown-unknown` target; skipped if missing |

`./configure` locates clang with hints in `/opt/homebrew/opt/llvm/bin`,
`/usr/local/opt/llvm/bin`, etc. (`scripts/buildgen/toolchains.py`) and stores
the resolved paths in `out/<dir>/buildgen-tools.json`. Override:
`./configure out/<dir> --clang=/path/to/llvm/bin/clang`. AppleClang fails at
configure with a fatal error. The build itself needs `ninja` 1.10+.
`docs/BUILD_SYSTEM.md` §3 lists every tool.

#### Build Target Triples

| Component        | Target triple            | Notes                                         |
|------------------|--------------------------|-----------------------------------------------|
| UEFI bootloader  | `x86_64-unknown-uefi` / `aarch64-unknown-windows` | PE/COFF             |
| Kernel           | `x86_64-elf` / `aarch64-elf` | Freestanding; x86_64 `-mcmodel=kernel -mno-red-zone`, aarch64 `-mcmodel=small` |
| Native ring-3 modules | `x86_64-elf` / `aarch64-elf` | `-mcmodel=small`                     |
| WASM modules     | `wasm32-unknown-unknown` | `-Oz -matomics -nostdlib`                     |
| Rust examples    | `wasm32-unknown-unknown` | via rustc                                     |
| Zig examples     | `wasm32-freestanding`    | via zig build-exe, `-mcpu generic+atomics`    |
| Go examples      | `wasm` (GOOS)            | via tinygo                                    |

---

### Primary Build Targets

The build is Kconfig + Ninja (`docs/BUILD_SYSTEM.md`). Every artifact,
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

After a full build, `out/<dir>/esp/` is the directory QEMU serves as the boot
FAT disk (staged by `scripts/stage_esp.py` from the plan `scripts/system/BUILD.py`
writes):

```
out/<dir>/esp/
├── EFI/BOOT/BOOTX64.EFI   (BOOTAA64.EFI on aarch64)
├── kernel.elf
├── kernel.cmdline
├── startup.nsh
├── initfs.img             (read by the bootloader)
├── apps/                  (calculator, doom, hello_<lang>, cli, vt, sysinit, ...)
├── examples/              (test probes and fixtures)
└── system/
    ├── sysinit.rc
    ├── services/          (sysinit, vt, cli, gfxcomp, fontsvc, keyring, logger, ...)
    ├── drivers/           (hardware drivers)
    ├── utils/             (command-line and graphical tools)
    ├── lib/               (.wlp libraries)
    ├── keys/              (trusted public keys)
    ├── sounds/            (SoundFont and samples)
    ├── fonts/             (roboto.ttf, roboto_mono.ttf, roboto_serif.ttf, icons.ttf)
    ├── keymaps/
    ├── net/               (interfaces, certificates/ca-certs.pem)
    ├── devices/           (created empty)
    └── devmgr/rules/default.rules
```

The tree depends on the configuration; `out/<dir>/esp-plan.json` lists it
exactly. `default.rules` is `scripts/system/devmgr/rules/default.<arch>.rules`
without the rules of switched-off drivers, plus the Kconfig-selected ones.

`out/<dir>/user.img` is a GPT disk image built from the repo `userfs/`
directory by `scripts/make_gpt_image.py`, exposed to the VM as the `/user`
mount point. `out/<dir>/wfs.img` (a bare volume) and `out/<dir>/wfs_virtio.img`
(the same content inside a GPT partition) are WFS volumes populated from
`scripts/wfs/` by `mkfs_wfs`, and `games.img` holds the doom game data. Interactive `run-qemu*` sessions
boot copies under `out/<dir>/run/`, so the fixtures the tests expect stay
unmodified.

---

### Initfs Contents

`out/<dir>/initfs.img` is a flat binary on the ESP: the bootloader reads
`\initfs.img` and hands it to the kernel in the boot info. Its manifest is
`scripts/initfs.<arch>.toml`; the two architectures differ only in the boot disk's
driver:

| Path in initfs                       | Bootstrap? | Module name       |
|--------------------------------------|------------|-------------------|
| `apps/chardev_client.wap`            | yes        | chardev_client    |
| `apps/init_smoke.wap`                | yes        | init_smoke        |
| `apps/native_call_min.wap`           | yes        | native-call-min   |
| `apps/native_call_smoke.wap`         | yes        | native-call-smoke |
| `apps/wamos_script.wap`              | yes        | wamos-script      |
| `system/services/wamos_script_broker.wap` | yes   | script-broker     |
| `apps/hello.rc`                      | yes        | script fixture    |
| `apps/surface_attach.wap`            | no         | surface-attach    |
| `apps/net_smoke.wap`                 | no         | net-smoke         |
| `apps/net_udp_echo.wap`              | no         | net-udp-echo      |
| `system/services/pci_bus.wap`        | yes        | pci-bus           |
| `system/services/acpi_bus.wap`       | yes        | acpi-bus          |
| `system/drivers/ata.wap` (x86_64), `virtio_blk.wap` (aarch64) | yes | ata, virtio-blk |
| `system/drivers/chardev_server.wap`  | yes        | chardev-server    |
| `system/drivers/fs_fat.wap`          | yes        | fs-fat            |
| `system/drivers/fs_init.wap`         | yes        | fs-init           |
| `system/drivers/fs_tmpfs.wap`        | yes        | fs-tmpfs          |
| `system/drivers/fbpci.wap`           | yes        | fbpci             |
| `system/drivers/partition_manager.wap` | yes      | partition-manager |
| `system/services/supervisor.wap`     | yes        | supervisor        |
| `system/services/fs_manager.wap`     | yes        | fs-manager        |
| `system/services/device_manager.wap` | yes        | device-manager    |
| `system/services/volume_manager.wap` | yes        | volume-manager    |
| `system/services/net_stack.wap`      | yes        | net-stack         |
| `devmgr/rules/default.rules`         | no         | initfs rule file, from `scripts/initfs/devmgr/rules/default.<arch>.rules` |

`native_call_min`, `native_call_smoke` and `init_smoke` are left out when
`WASMOS_BOOT_SELFTESTS` is off.

The bootloader puts every entry of kind `wasmos_app` into the boot-info module
table, from which modules can be started before any filesystem is mounted. All
entries are readable as files once `fs-init` has started. The entry `flags`
field is reserved: `scripts/make_initfs.py` writes it as zero and nothing reads
it ([04-boot-and-handoff.md](04-boot-and-handoff.md#initfs-format)).

---

### Validation Targets

#### Pre-Commit Gate (required for runtime-affecting changes)

```
ninja -C out/<dir> run-qemu-test
```

Runs `scripts/qemu_halt_test.py`: boots QEMU, checks an early kernel line and the
desktop and net-stack startup lines, waits for the `wamos>` prompt, sends `halt`
and requires QEMU to power off. The boot budget is 120 seconds
(`WASMOS_QEMU_TEST_TIMEOUT` raises the budget for slow TCG hosts).

#### Full CLI Integration Suite

```
ninja -C out/<dir> run-qemu-cli-test
```

Brings `out/<dir>/esp` and the disk images up to date, sets `WASMOS_QEMU_ISOLATE_ESP=1`, then
runs `scripts/run_unittest_suite.py --start-dir tests`. This discovers and
runs all `test_*.py` files in `tests/` as Python `unittest` cases, most
driving a `QemuSession` against a fresh ESP copy. `WASMOS_TEST_BATTERY=<name>`
limits the run to one battery of `tests/batteries.json`.

`scripts/ci_battery_handoff.py` runs the same target on a host without the
build toolchain: `save` stores the target's command and environment in
`<dir>/run-env.json` with repository paths relative, `run` replays it in
another checkout, where a non-empty variable of the running host (its
firmware, its emulator) wins, and refuses a tree that lacks a stored path,
`.config` or `esp-plan.json`. CI builds each runtime's tree once and runs every
QEMU battery from it this way; the cells `self_hosted` lists in
`tests/batteries.json` run on a self-hosted arm64 runner (Raspberry Pi 4) under
KVM on a GICv2 guest, except for a pull request from a fork.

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

C suites are built with `clang -std=c11 -Wall -Wextra -Werror`; some are
ThreadSanitizer or AddressSanitizer builds, and the Zig, Rust, Go and
AssemblyScript suites run with their own tools. No QEMU required.

#### Ring3 Isolation Gate

```
ninja -C out/<dir> strict-ring3
```

Runs `run-qemu-test` followed by `run-qemu-ring3-test`. The ring3 test
configures a wasm3 tree at `out/<dir>/ring3` (`configure --reseed` from
`configs/wasmos_defconfig` with `--set WASMOS_RING3_SMOKE=y`,
`--set WASMOS_PM_TEST_HOOKS=y` and the parent tree's architecture) and runs its
marker check there. The ring3 test asserts serial markers covering ABI
correctness, syscall enforcement, IPC permissions and fault isolation. See `25-diagnostics-status.md` for the full marker list.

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
