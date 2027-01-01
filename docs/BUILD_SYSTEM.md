# WASMOS Build System

`./configure` generates a Ninja build from Kconfig and per-directory `BUILD.py`
manifests. This document covers the build directory model, tool discovery,
configuration, the manifest API, every kind of artifact the build produces, the
run and test targets, and how to add a component.

---

## Contents

1. [Quick Reference](#1-quick-reference)
2. [Build Directory](#2-build-directory)
3. [Requirements and Tool Discovery](#3-requirements-and-tool-discovery)
4. [Configuration (Kconfig)](#4-configuration-kconfig)
5. [Layout](#5-layout)
6. [Toolchain Profiles](#6-toolchain-profiles)
7. [Manifest API](#7-manifest-api)
8. [Artifacts](#8-artifacts)
9. [Run and Test Targets](#9-run-and-test-targets)
10. [Quality Gates and the Compile Database](#10-quality-gates-and-the-compile-database)
11. [ESP Layout](#11-esp-layout)
12. [Adding a Component](#12-adding-a-component)

---

## 1. Quick Reference

```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig   # once per build directory
ninja -C out/warp-smp                     # everything: kernel, loader, modules, ESP, images
ninja -C out/warp-smp kernel              # one piece (bootloader, modules, esp, wasmos-sdk, ...)
ninja -C out/warp-smp run-qemu-test       # boot + halt gate
ninja -C out/warp-smp run-kernel-unit-tests
ninja -C out/warp-smp fmt-check lint      # quality gates
ninja -C out/warp-smp menuconfig          # edit out/warp-smp/.config
```

Without a directory, `configure` uses `out/default` (`./configure
configs/x86_64_warp_smp_defconfig`), the directory the shared CLion run configurations
and `scripts/quality.sh` assume.

`scripts/run_config.sh <config>[+<fragment>...] [target]` configures
`out/<config>[+<fragment>...]` from `configs/<config>_defconfig` and the named
fragments (Section 2) on first use and builds the target.

---

## 2. Build Directory

A build directory is `.config` plus `build.ninja`. `configure` seeds `.config`
once from the given defconfig (`configs/wasmos_defconfig` by default) and never
re-reads the source tree's copy; `--reseed` replaces it, and `--set
SYMBOL=VALUE` (repeatable; `y`/`n` for bools) overrides individual symbols.
kconfiglib resolves the file against `Kconfig` on every generation, so defaults
and dependencies (for example `WASMOS_SMP` requiring `WASMOS_IRQ_IOAPIC`) apply
without any build-system logic, and the resolved file is written back.

`--fragment NAME|PATH` (repeatable) merges a Kconfig fragment, a partial
`.config` in `.config` syntax: `configs/fragments/NAME.config`, or any file by
path. Fragments apply in command-line order, then the `--set` assignments, onto
the defconfig when the directory is seeded and onto its existing `.config`
otherwise; a later assignment of a symbol wins. configure resolves the merged
file before it replaces `.config`, and fails, leaving `.config` as it was, when
an assignment does not hold in the result: an unknown symbol, an unmet
`depends on`, a `select` forcing the opposite value, an unquoted string.

| Fragment | Assigns | Use |
|----------|---------|-----|
| `no-games` | `WASMOS_GAMES_IMAGE=n` | no WAD download; CI's trees |
| `sched-stress` | `WASMOS_SCHED_SMP_STRESS=y` | `run-qemu-sched-stress-test` (an SMP defconfig) |
| `trace` | `WASMOS_TRACE=y` | verbose kernel and guest tracing |
| `trace-mem` | `WASMOS_TRACE_MEM=y` | the copy trace: libc's memory functions timed by the kernel (doc 25, "Copy Trace"); `tests/test_mem_trace.py` checks the report only on such a tree |
| `ring3-smoke` | `WASMOS_RING3_SMOKE=y`, `WASMOS_PM_TEST_HOOKS=y` | the ring-3 shadow trees (`run-qemu-ring3-*-test`) |

A ring-3 shadow tree is reseeded from `configs/wasmos_defconfig` with the
`ring3-smoke` fragment, beside its parent (`<build-dir>/ring3*`). It takes from
its parent the tool paths (`SHADOW_TOOLS`, `--cargo` included), the compiler
launcher, the architecture, and `WASMOS_TRACE`, `WASMOS_TLS_CA_BUNDLE_FETCH`,
`RUST_ENABLE` and `GO_ENABLE` (`SHADOW_SWITCHES`, `scripts/system/BUILD.py`):
a tree configured without Rust builds its shadow trees without Rust.

`build.ninja` regenerates itself when `.config`, a Kconfig file, a `BUILD.py`
manifest, a directory a manifest globbed, `configure` or
`scripts/buildgen/*.py` changes. Re-running `configure` is needed only to change
tool paths.

One build directory holds one configuration. Two configurations (single and
SMP, or x86_64 and aarch64) are two directories; nothing in one can influence the
other.

Every compiled object is its own build edge with a compiler depfile, so header
dependencies are exact and compiles run in parallel. Final artifacts sit at the
build-directory root (`kernel.elf`, `BOOTX64.EFI`, `<module>.wasm`,
`<module>.wap`, `initfs.img`, `wfs.img`, ...); objects under
`obj/<profile>/<source path relative to the repo>.o`, so equal basenames in
different directories never collide.

---

## 3. Requirements and Tool Discovery

`configure` resolves every external tool once and records it in
`<dir>/buildgen-tools.json`; regeneration reuses that record, so a build
directory keeps the toolchain it was configured with.

| Tool | Purpose | Override |
|------|---------|----------|
| `clang`, `clang++` (LLVM 19 or newer, not AppleClang) | UEFI, kernel, native, wasm32 and host compiles | `--clang=`, `--clangxx=` |
| `ld.lld`, `lld-link` | kernel/native ELF links; UEFI PE/COFF link | `--ld.lld=`, `--lld-link=` |
| `llvm-objcopy`, `llvm-nm`, `llvm-ar`; `llvm-ranlib`, `llvm-strip`, `llvm-objdump` | blobs, kallsyms, archives; required by discovery | `--llvm-objcopy=`, `--llvm-nm=`, `--llvm-ar=` |
| `wasm-ld` | recorded for the SDK's `wasmos-ld` face | `--wasm-ld=` |
| Python 3 + `kconfiglib`, `fonttools` | the generator, Kconfig, staging scripts, font generation, test runners | run `configure` with that Python |
| `ninja` 1.10+ | executes the build | on `PATH` |
| `zig` 0.17.x, `asc` | required: core components are written in Zig and AssemblyScript (`WASMOS_CORE_LANGUAGES`) | `--zig=`, `--asc=` |
| `rustc`, `tinygo` + `wasm-opt` | optional guest languages | `--rustc=`, `--tinygo=`, `--wasm-opt=` |
| `cargo` of Rust `RUST_LIBRARY_TOOLCHAIN` (`scripts/buildgen/toolchains.py`, 1.94.0) with `rust-src`, `clippy`, `rustfmt` and the `wasm32-unknown-unknown` target | Rust libraries (`libvector.wlp`, `librustwlp.wlp`; `cargo_wasm_module`): core and alloc rebuilt position-independent (`-Zbuild-std`, offline); `cargo fmt` and `cargo clippy` in the quality gates. Found among rustup's toolchains (never installed by configure). With `RUST_ENABLE` on (the default) and `WASMOS_LIB_VECTOR` on (the default), a tree without it fails the default build, `run-kernel-unit-tests` (the SDK stages `libvector.wlp`) and `lint` naming what is missing, and configure warns; `--set RUST_ENABLE=n` builds and gates such a tree without Rust (no Rust library, no Cargo crate formatted or linted). `.github/scripts/install-rust.sh` installs it | `--cargo=` (its sibling `rustc` must be that release) |
| `.cache/cargo-vendor/rust-<release>-<key>` (`scripts/fetch_cargo_vendor.py`, target `cargo-vendor`), linked as `<build-dir>/cargo/vendor` | the crates.io sources of every Cargo crate (`CARGO_CRATES` in `toolchains.py`) and of the release's standard library, read offline. A set is named by its key (the release and every crate's manifest and lockfile), filled once beside its name and renamed into place, and never changed afterwards, so the build directories and worktrees of a checkout share sets without disturbing each other; a new release or lockfile vendors a new set, with network access. The step runs on every build and vendors a missing set again. Sets no build directory links stay until removed by hand. CI caches the directory under the set's key (`install-rust.sh`'s `vendor-key`) | none |
| `qemu-system-x86_64`, OVMF firmware | x86_64 run and test targets | `--qemu=`, `--ovmf-code=`, `--ovmf-vars=` |
| `qemu-system-aarch64`, edk2 aarch64 firmware | aarch64 run and test targets | `--qemu-aarch64=`, `--aavmf-code=`, `--aavmf-vars=` |
| a QEMU offering `virtio-gpu-gl-pci` (virgl) | `run-qemu-3d` only | `--qemu-gl=`, `--qemu-gl-aarch64=` |
| `git`, a C++ compiler + `make`; SDL2 for the display | `run-bochs*` (fetches and builds Bochs `WASMOS_BOCHS_COMMIT` into `.cache/bochs` on first use) | `--set WASMOS_BOCHS_COMMIT=`, `WASMOS_BOCHS_REPO=`; `sdl2-config` on `PATH` |
| `clang-format`, `clang-tidy`, `llvm-config`, `black`, `ruff`, `gofmt`, `go`, `rustfmt` | quality gates | `CLANG_FORMAT` pins the formatter |
| `ccache` | optional: launcher of the C/C++ compile edges ([Compiler Cache](#compiler-cache)) | `--ccache=`, `--no-ccache` |

AppleClang is rejected. On macOS: `brew install llvm lld qemu ninja` and
`python3 -m pip install kconfiglib fonttools`. OVMF candidates are searched in the common
Homebrew and distribution paths; an i386 vars store beside x86_64 firmware is
dropped because it hangs the boot. No aarch64 vars store is discovered, so edk2
keeps its variables in RAM unless `--aavmf-vars=` names one. `WASMOS_CLANG_TIDY_INCLUDE_DIR` (or
`--clang-tidy-include=`) supplies `clang-tidy/*.h` when the LLVM install lacks
them.

`configure` also looks for a 3D-capable QEMU for `run-qemu-3d`
(`scripts/qemu_gl.py`): the tree's own QEMU when `-device help` lists
`virtio-gpu-gl-pci`, else the build `fetch-qemu-gl` unpacked into
`<repo>/.cache/qemu-gl`. It reports which one it took, or why there is none.
Stock QEMU on macOS has no OpenGL display; there the hint names the virgl build
at github.com/Samu-K/macos-qemu-ql, and in an interactive terminal configure
offers to fetch the pinned release (`WASMOS_NO_PROMPT=1` skips the question).
The release is pinned in Kconfig (`WASMOS_QEMU_GL_REPOSITORY`,
`WASMOS_QEMU_GL_RELEASE`, `WASMOS_QEMU_GL_SHA256`, menu "Emulation (QEMU)"); the
fetched archive is kept only when its SHA-256 matches, each release unpacks into
its own directory, and the build never replaces the QEMU the test targets use.

### Compiler Cache

When `ccache` is on `PATH`, `configure` records it and the build runs every
C/C++ compile through it; `configure` prints the ccache and the cache directory
it uses. Without one, the build is the same as before: `build.ninja` carries no
launcher at all. `--no-ccache` turns it off for a build directory and
`--ccache=<path>` names a specific one (recorded as an absolute path); like the
tool paths, the choice stays with the directory
(`buildgen-overrides.json`). `--ccache=auto` forgets it: the directory goes
back to the ccache on `PATH`, or to none when there is none. A build directory
configured before ccache was installed picks it up at its next `./configure`.
The ring-3 shadow trees (`run-qemu-ring3-test` and its siblings) are configured
with their parent's choice, `--no-ccache` included.

| Compiles | Through ccache |
|----------|----------------|
| `cc` rule edges: kernel, loader, native modules, probes, SDK archives (`wasm32`), host tools (`warp_aot`), the host objects of unit tests built with `compile()` | yes: `$launcher` in the rule (`toolchains.compiler_launcher`) |
| guest C/C++ objects (`wasmos_rules.guest`) | yes: the edge sets `WASMOS_CC_LAUNCHER`, which `wasmos-clang -c` runs its compiler through |
| unit tests compiled and linked by one multi-source command (`tests/unit/BUILD.py`), every link, Zig/Rust/Go/AssemblyScript, WARP AOT | no: ccache caches single-source `-c` compiles only |

The cache is `<checkout>/.cache/ccache` (gitignored), where `<checkout>` is the
main working tree: every build directory and every linked git worktree of one
checkout share it. Its size limit is ccache's own (5 GiB by default);
`CCACHE_DIR=.cache/ccache ccache -M 2G` changes it and
`CCACHE_DIR=.cache/ccache ccache -s` prints the statistics. `CCACHE_DISABLE=1
ninja ...` bypasses the cache for one build.

The settings are part of each compile command (`toolchains.ccache_environment`),
so they do not depend on the shell or on the user's ccache configuration:

| Setting | Why |
|---------|-----|
| `CCACHE_DIR=<checkout>/.cache/ccache` | one cache per checkout |
| `CCACHE_BASEDIR=<source tree>` | paths under the source tree, which the build passes absolute (`-I`, `-include`, `--sysroot`, the source itself), reach the compiler relative to the build directory, so build directories at the same depth below their source tree (`out/<name>`) share results, across worktrees too. Tool directories outside the tree (`-B`, the clang resource directory) stay absolute and are the same for every tree on one machine |
| `CCACHE_NOHASHDIR=1` | the build directory is not part of the key of an object compiled with `-g` (kernel, loader); those profiles add `-ffile-compilation-dir=.` under ccache, so the object does not record it either |
| `CCACHE_DEPEND=1` | an object's inputs are the files in the compiler's depfile (`-MD`, on every compile edge). A file read by `#embed` is listed there and nowhere in preprocessor output: without depend mode ccache serves the object built from the embed's previous content (`tests/test_buildgen_ccache.py`) |

Depfiles come out of the cache with the same relative paths, so they are valid
in the build directory that receives them, and ninja's header dependencies stay
exact.

A build through ccache records no absolute source-tree or build-directory
path, which is what lets an object move between build directories and
worktrees. It differs from a build without ccache in two ways: `__FILE__`
expands to a path relative to the build directory
(`../../libs/lwip/src/core/tcp.c`), and DWARF carries the same relative file
names with `DW_AT_comp_dir` `.` (`-ffile-compilation-dir=.` in the `-g`
profiles, `toolchains.profiles`). Debug information therefore resolves from the
build directory that holds the object: run `gdb`, `llvm-addr2line` and
`scripts/decode_kernel_panic.py` there, or give the debugger the directory
(`directory out/<name>` in gdb). Code generation is not affected.

`compile_commands.json` never contains the launcher: `lint`, clangd and CLion
replay the real compiler.

A compile whose flags name the build directory in an option ccache does not
treat as a path (`--embed-dir=`, used by the workbench) hits only within its own
build directory.

---

## 4. Configuration (Kconfig)

Every build option is a Kconfig symbol (`Kconfig` at the repository root). The
tracked defconfigs in `configs/` pin the target architecture and the CPU
topology. `menuconfig` shows the symbols in top-level menus by the
part of the system they configure; a symbol keeps its name when it moves
between menus, since defconfigs, `b.cfg` and the `-D` flags name it.

| Menu | Symbol | Default | Effect |
|------|--------|---------|--------|
| Target | `WASMOS_ARCH_X86_64` / `_AARCH64` | `X86_64` | target architecture: compiler triples, code model, boot file name, QEMU machine and firmware (`ARCHES` in `toolchains.py`). the IRQ-mode choice is x86_64-only |
| Kernel | `WASMOS_KERNEL_OPT_O0` / `_O1` / `_O2` / `_OS` | `O2` | optimization level (`-O0`/`-O1`/`-O2`/`-Os`) of every C and C++ object in `kernel.elf`: the `kernel`, `kernel-warp` and `kernel-warp-lib` profiles (Section 6). `O0` is the GDB debugging build: every local stays in its stack slot and every line keeps its own code |
| Kernel | `WASMOS_WARP_RUNTIME_LOAD_AOT` | `y` | load bundled AOT binaries at runtime |
| Kernel | `WASMOS_IRQ_PIC` / `_LAPIC` / `_IOAPIC` | `IOAPIC` | `-DWASMOS_IRQ_MODE=0/1/2` |
| Kernel | `WASMOS_SMP` | `n` (on x86_64 depends on `IOAPIC`) | `-DWASMOS_SMP`; QEMU runs with `WASMOS_QEMU_SMP_CPUS` CPUs |
| Kernel | `WASMOS_SCHED_CALLER_CPU_BIAS` | `y` | `-DWASMOS_SCHED_CALLER_CPU_BIAS` |
| Kernel | `WASMOS_PM_LIST_LINKED` / `_ARRAY_CHUNK`, `WASMOS_PM_LIST_ARRAY_CHUNK_CAP` | linked, 16 | PM list backend |
| Kernel > Boot command line | `WASMOS_CMDLINE_LOG_UART`, `WASMOS_CMDLINE_LINMEM_SLOTS`, `WASMOS_CMDLINE_EXTRA` | off, 0, `""` | generate `\kernel.cmdline`: `log.serial=com2`, `linmem.slots=N`, extra options verbatim (all land in kenv); the harness appends a session's own options |
| Drivers | `WASMOS_RTC_PL031` / `_EFI` | `PL031` | aarch64 clock driver, the only one of the two built (x86_64 always uses CMOS) |
| Drivers | `WASMOS_DRV_<NAME>` for every driver, grouped by device class; `WASMOS_REQUIRED_DRIVERS` (no prompt) | `y` | component switches (Section 7). A driver for one architecture's hardware depends on it and is neither shown nor built for the other; the drivers the boot needs (the initfs set and boot disk, the virtio-blk system disk transport, console and kernel-log ports, firmware framebuffer, x86_64 clock, WFS) are selected by `WASMOS_REQUIRED_DRIVERS` and show as fixed. The menu is `src/drivers/Kconfig`; each switch is defined beside its driver |
| System services | `WASMOS_SVC_LOGGER`, `_AUDIO` (needs a sound driver), `_MIDI` (needs `_AUDIO`), `_FONTSVC`, `_WORKBENCH`, `_FILECHOOSER` (both need `_FONTSVC`), `_APPREG` | `y` | component switches (Section 7) for the services sysinit starts only when installed; the initfs services and sysinit's `class=required` units have none. The menu is `src/services/Kconfig` |
| Utilities | `WASMOS_UTIL_<NAME>` for every tool under `src/utils/` but `mkdir` | `y` | component switches (Section 7); `explorer` and `terminal` depend on `_FONTSVC`, `play` and `player` on `_AUDIO` (`player` also on `_FILECHOOSER`), `apps` on `_WORKBENCH`, `pkg` on `_APPREG`. `play` carries the sample sounds. The menu is `src/utils/Kconfig` |
| Libraries | `WASMOS_LIB_ZLIB`, `WASMOS_LIB_ZSTD`, `WASMOS_LIB_BZIP2`, `WASMOS_LIB_LZMA`, `WASMOS_LIB_COMPRESS` | `y` | component switches (Section 7) for the system libraries a tree can leave out: off, `libz.wlp` and `libz.a` (`libzstd.wlp` and `libzstd.a`, `libbz2.wlp` and `libbz2.a`, `liblzma.wlp` and `liblzma.a`, `libcompress.wlp` and `libcompress.a`), its SDK headers and bindings (`SWITCHED_LIBRARIES` in `scripts/sdk/BUILD.py`) and the probes that need it are neither built nor installed. The menu is the root `Kconfig`; each switch is defined beside its library. `WASMOS_LIB_COMPRESS` depends on `WASMOS_LIB_ZLIB`, and its methods follow the codec switches: each of `WASMOS_LIB_ZSTD`, `_BZIP2`, `_LZMA` on adds its method and its library to `libcompress.wlp`'s NEEDED (`scripts/buildgen/minizip_sources.py`) |
| Audio | `WASMOS_MIDI_SOUNDFONT_GENERALUSER` / `_TIMGM6MB` / `_FLUIDR3` / `_NONE` | GeneralUser (needs `WASMOS_SVC_MIDI`) | the SoundFont downloaded once (`scripts/fetch_soundfont.py`) and installed as `system/sounds/gm.sf2`; `_NONE` keeps the build offline |
| User interface > Keyboard layouts | `WASMOS_KEYMAP_<LAYOUT>[_<VARIANT>]` for every XKB layout and variant; `WASMOS_KEYMAP_DEFAULT_<...>` | `WASMOS_KEYMAP_US` on, the rest off; default US | a switch installs `/wasmos/system/keymaps/<layout>[-<variant>].kmap` (a variant's needs its layout's); the "Default keyboard layout" choice, offering the switched-on layouts, is the vt's fallback (`-DVT_KEYMAP_DEFAULT`). The menu `scripts/system/keymaps/Kconfig` is generated by `scripts/gen_keymaps.py` (doc 19, "Keymap files") |
| User interface | `WASMOS_DISPLAY_WIDTH`, `WASMOS_DISPLAY_HEIGHT` | 1280, 800 | the boot loader's preferred GOP mode; the interactive targets size a virtio GPU to it |
| User interface | `WASMOS_FONTS_ALL_WEIGHTS` | `n` (needs `WASMOS_SVC_FONTSVC`) | also install all 50 Roboto files under `/wasmos/system/fonts/roboto/`; without the font service no font is installed |
| Package signing | `WASMOS_SIGNING_KEY`, `WASMOS_APP_SIGNING_KEY` | `""` | Ed25519 seeds for system and app packages; empty creates development seeds in `signing/` |
| Package signing | `WASMOS_TEST_SIGNING_KEYS` | `y` | generate and trust the RSA test key and pack the RSA-signed fixtures |
| Applications | `AS_ENABLE`, `RUST_ENABLE`, `GO_ENABLE`, `ZIG_ENABLE` | `y` | build that language's modules. Zig and AssemblyScript carry core components: `WASMOS_CORE_LANGUAGES` keeps them on and configure fails without `zig`/`asc`. A Rust or Go module whose switch is off or whose tool is missing is not built and counts as switched off |
| Applications | `WASMOS_EXAMPLES_VOLUME` | `y` | build `examples.img`, mounted at `/examples` (Section 11): the examples, the language and SDK hellos, the test probes and their libraries. Off, every `/examples/` destination is switched off, `WASMOS_EXAMPLE_BASIC`, `WASMOS_TEST_PROBES` and `WASMOS_APP_DOOM` are unavailable, and the default `PATH`, `APP_PATH` and library search name no `/examples` directory ([System Volumes](architecture/42-system-volumes-and-search-paths.md), Decisions 10-12) |
| Applications | `WASMOS_EXAMPLE_APPS` (`WASMOS_APP_DOOM`, `_TETRIS`, `_MINESWEEPER`, `_CALCULATOR`, `_GFX_SMOKE`), `WASMOS_EXAMPLE_BASIC` (`WASMOS_EXAMPLE_HELLO_{C,ZIG,RUST,GO,AS}`, `_SDK_HELLO`), `WASMOS_TEST_PROBES` (`WASMOS_PROBE_<NAME>` per probe directory) | `y` | three groups, each switching off its items, and a component switch per item (Section 7, `examples/Kconfig`); sysinit starts the calculator and gfx_smoke when installed; the initfs and kernel-image examples have no switch |
| Applications > Games | `WASMOS_GAMES_IMAGE` (needs `WASMOS_APP_DOOM`), the `WASMOS_GAMES_WAD_*` choice, `WASMOS_GAMES_EXTRA_WAD_DIR`, `WASMOS_DOOM_IWAD` | `y`, Freedoom | `games.img` at `/games`: the downloaded WAD pack, extra WADs, Doom's default IWAD |
| Networking | `WASMOS_NET_STATIC` / `_DHCP`, `WASMOS_NET_ADDRESS`, `_NETMASK`, `_GATEWAY`, `_DNS` | static 10.0.2.15/24 via 10.0.2.2, DNS 10.0.2.3 | generate `/wasmos/system/net/interfaces` for net-stack |
| Networking | `WASMOS_TLS_CA_BUNDLE_FETCH` | `y` | download the pinned CA bundle (`scripts/fetch_ca_certs.py`) and install it as `/wasmos/system/net/certificates/ca-certs.pem`; off keeps the build offline and leaves net-stack without a trust store unless one is placed in the source tree |
| Emulation (QEMU) | `WASMOS_QEMU_MEMORY_MB`, `WASMOS_QEMU_SMP_CPUS` | 512 (1024 with `_FLUIDR3`), 4 | `-m` and `-smp` for every QEMU target, the harness included (`WASMOS_QEMU_MEMORY`, `WASMOS_QEMU_SMP_COUNT`) |
| Emulation (QEMU) | `WASMOS_QEMU_NET_USER` / `_VMNET_SHARED` / `_VMNET_BRIDGED` / `_BRIDGE` / `_NONE`, `WASMOS_QEMU_NET_IFNAME` | user (none without `WASMOS_DRV_VIRTIO_NET`) | the interactive targets' NIC backend (vmnet on macOS, a bridge on Linux); the tests stay on user-mode NAT |
| Emulation (QEMU) | `WASMOS_QEMU_SOUND_VIRTIO` / `_AC97` (x86_64) / `_NONE`; `WASMOS_QEMU_AUDIO_COREAUDIO` / `_PA` / `_PIPEWIRE` / `_ALSA` / `_WAV` / `_NONE` | virtio when `WASMOS_DRV_VIRTIO_SND`; Core Audio on macOS, PulseAudio on Linux | the interactive targets' sound card and its host output (`_WAV` records `run/audio.wav` at 48 kHz); appended after the drives so no disk's PCI slot moves |
| Emulation (QEMU) | `WASMOS_QEMU_RUN_RNG`, `WASMOS_QEMU_RUN_DISKS` | `WASMOS_DRV_VIRTIO_RNG`, `y` | the interactive targets' virtio-rng and extra disks (WFS volumes, games disk). The whole "Devices of the interactive run targets" menu leaves the test targets alone |
| Emulation (QEMU) | `QEMU_GDB_PORT` | 1234 | `run-qemu-debug` |
| Emulation (QEMU) | `WASMOS_QEMU_FULL_GRAB` | `y` on a macOS host | `run-qemu-ui` opens `-display cocoa,full-grab=on`, so macOS's own shortcuts reach the guest while the window holds the grab; offered only when `WASMOS_HOST_MACOS` (computed from `uname -s` on every configure) is set |
| Emulation (QEMU) | `WASMOS_QEMU_ZOOM_TO_FIT`, `WASMOS_QEMU_FULL_SCREEN` | `n` | `run-qemu-ui` and `run-qemu-3d` add `zoom-to-fit=on` (the guest display stretches to the window) and `full-screen=on` to the cocoa `-display`; macOS hosts only, like `WASMOS_QEMU_FULL_GRAB` |
| Emulation (QEMU) | `WASMOS_QEMU_GL_REPOSITORY`, `_RELEASE`, `_SHA256` | pinned release | the build `fetch-qemu-gl` downloads (Section 3) |
| Emulation (Bochs) | `WASMOS_BOCHS_REPO`, `WASMOS_BOCHS_COMMIT` | upstream, pinned commit | the Bochs `run-bochs*` builds; x86_64 only |
| Debugging and testing | `WASMOS_BOOT_SELFTESTS` | `y` | the kernel's boot self-tests and the initfs probes init spawns; the script broker starts either way. Tests that read their lines use `requires_option` |
| Debugging and testing | `WASMOS_TRACE` | `n` | `-DWASMOS_TRACE` for kernel and guests; gfx-compositor's `gfx_trace` |
| Debugging and testing | `WASMOS_RING3_SMOKE`, `WASMOS_RING3_THREAD_LIFECYCLE_SMOKE` | `n` | ring-3 probe spawn defaults |
| Debugging and testing | `WASMOS_PM_TEST_HOOKS` | `n` | process-manager test injection hooks |
| Debugging and testing | `WASMOS_SCHED_SMP_STRESS` | `n` | `-DWASMOS_SCHED_SMP_STRESS=1` (for `run-qemu-sched-stress-test`) |

The mapping from symbols to compile flags lives in one place,
`scripts/buildgen/toolchains.py`.

kconfiglib resolves `rsource`d files relative to `$srctree`, not the working
directory; `buildgen.py` sets it to the Kconfig's directory. Without it the
file set differs between invocations and `build.ninja` regenerates on every run.

---

## 5. Layout

| Path | Role |
|------|------|
| `configure` | Entry point: seed `.config`, discover tools, generate |
| `scripts/buildgen/buildgen.py` | Project-agnostic core: Kconfig view, ninja writer, manifest API |
| `scripts/buildgen/toolchains.py` | Tool discovery and named toolchain profiles |
| `scripts/buildgen/wasmos_rules.py` | WASMOS helpers: guest and native modules, packing/AOT, ESP install, kernel blobs |
| `BUILD.py` (root) | Host packer, `[deps]` check, `b.subdir(...)` in dependency order, quality targets |
| `<component>/BUILD.py` | What one component builds |
| `scripts/sdk/BUILD.py`, `scripts/sdk_stage.py` | The staged SDK |
| `scripts/system/BUILD.py`, `scripts/stage_esp.py` | initfs, ESP, disk images, `run-qemu*` targets (loaded after every component) |
| `tests/unit/BUILD.py` | Host unit tests |
| `tools/clang_tidy_wasmos/BUILD.py` | The wasmos clang-tidy plugin |

Exports flow downward: a manifest reads what an earlier one published in
`b.exports`, so the root manifest's `subdir` order is the dependency order.

---

## 6. Toolchain Profiles

A profile is one target class: compiler, the flags every object of that class
shares, and linker. Manifests select one with `b.toolchain(name)` and add only
component-specific flags.

| Profile | Target | Used for |
|---------|--------|----------|
| `efi` | `x86_64-unknown-uefi` / `aarch64-unknown-windows`, lld-link | `BOOTX64.EFI` / `BOOTAA64.EFI` |
| `kernel` | `x86_64-elf` / `aarch64-elf`, ld.lld | kernel C/C++/asm |
| `kernel-warp` | as `kernel`, C++14 with exceptions and RTTI | the kernel's WARP glue |
| `kernel-warp-lib` | as `kernel-warp`, `-mno-implicit-float` in place of `-mgeneral-regs-only` | vendored WARP (`libs/warp`) |
| `probe` | `<arch>-unknown-none-elf` | ring-3 native probe blobs |
| `native` | `x86_64-elf` / `aarch64-elf`, flags per module | native ring-3 drivers and services |
| `wasm32` | `wasm32-unknown-unknown` | sysroot libc (with the wasm libsys runtime) and libraries |
| `host` | host clang | `make_wasmos_app`, `mkfs_wfs`, `warp_aot` |

Kernel C and C++ carry the `WASMOS_KERNEL_OPT` level, `-fno-strict-aliasing`
and `-mgeneral-regs-only` on both architectures: no FP/SIMD register holds
kernel data, since an interrupt taken in kernel mode does not save them
([Threading and Lifecycle](architecture/08-threading-and-lifecycle.md),
"FP/SIMD state"), and floating point does not compile (aarch64) or does not
link (x86_64, soft-float calls). Vendored WARP holds wasm `f32`/`f64` values
in C++ floats and is not edited, so `kernel-warp-lib` keeps the FP/SIMD
registers for that explicit floating point and forbids them for everything
else (`-mno-implicit-float`); it runs in thread context only, and ring-0 code
is never preempted. The assembler sources take none of these flags. The
ring-3 probes keep `-Os`.

Every per-architecture value outside the sources is one `Arch` entry in
`ARCHES` (`toolchains.py`): triples, code-model flags, the ELF format of kernel
blobs, the Zig target, the native coroutine assembly, the boot file name, and
the QEMU binary, machine and firmware keys. Profiles, manifests
(`toolchains.arch(b.cfg)`) and the QEMU harness read it, so a new architecture
is a new entry there rather than an edit to every manifest. clang has no
aarch64 UEFI triple; the Windows triple emits the same PE/COFF with AAPCS64. `b.toolchain(name, overrides={...})` evaluates the
profiles as if some Kconfig symbols had other values; the kernel uses it to
index the other runtime's glue.

Assembly (`.S`) sources go through the C preprocessor, so a comment line
beginning `# include` is parsed as `#include`. Zig scopes each `-I` by its
position relative to `-M<name>=`: includes listed before a module's `-M` belong
to that module, so reordering the argument list silently drops them
(`scripts/buildgen/wasmos_rules.py`, the native Zig object rule).

---

## 7. Manifest API

A manifest defines `build(b)`. The `Builder` it receives is scoped to the
manifest's directory (`scripts/buildgen/buildgen.py`):

- `b.cfg.SYMBOL` — the resolved Kconfig value (bool, int or str);
  `b.cfg.flag(name)` gives a bool as `0`/`1` for `-DNAME=` defines.
- `b.src(path)` / `b.srcs(*paths)` — absolute source paths; `b.glob(pattern,
  root=...)` globs at generation time (`**` recurses) and makes every matched
  directory a regeneration input.
- `b.toolchain(name).compile(sources, flags=..., cflags=..., cxxflags=...,
  subdir=...)`, `.archive(out, objs)`, `.link(out, objs, flags=...)`.
- `b.command(outputs, argv, inputs=..., implicit=..., cwd=..., depfile=...)` —
  a custom step (an argv, or a list of argvs run in sequence); runs in the build
  directory unless `cwd` is given.
- `b.run_target(name, argv, deps=..., env=..., cwd=...)` — an always-run target
  with the terminal attached (QEMU sessions, test runners).
- `b.write_file(path, text)` — a generated input written at generation time,
  touched only when its content changes.
- `b.index(source, argv)` — a `compile_commands.json` entry without a build edge
  (Section 10).
- `b.alias(name, *targets, default=False)` — a phony target; `b.exports` — the
  shared namespace; `b.subdir(*dirs)` — load child manifests.

A component that can be left out of the image names its Kconfig bool in a
module-level `CONFIG = "WASMOS_..."` in its `BUILD.py`; the symbol is defined
in a `Kconfig` file beside the manifest, `rsource`d from its parent's menu.
Switched off, the manifest still runs, against a scratch graph that builds
nothing; the ESP paths it would have installed go to the export
`esp.files.off`. From that list `scripts/system/BUILD.py` removes the packages
from an existing ESP and drops the system rules (`RUN+=`) that run them; a rule
naming a package that neither the ESP, the initfs nor a switched-off component
provides fails configure. A `CONFIG` naming no Kconfig bool fails configure.
A manifest that builds several components (`examples/<language>/BUILD.py`)
wraps each in `with b.component("WASMOS_...") as c:` and builds it through `c`,
which is the manifest's own builder when the symbol is on and a scratch one
when it is off.

Integration tests skip a switched-off subject (`scripts/qemu_test_framework.py`):
a command that runs one skips its test, and a test that needs one otherwise
declares `requires_package("<system path>", ...)`. Both skip only when the
build's `wasmos-plan.json` lists the package as switched off. A component that consumes
another's build output (a fixture packed from a utility's module) builds that
part only when the other is on.

`scripts/buildgen/wasmos_rules.py` adds the WASMOS-specific steps:

- `guest(b, name, sources, manifest=None, lang="c", flags=(), wasm=None,
  aot=None, cxx=False, libs=(), embeds=(), shared=False, pie=False)` — build a module with the staged SDK driver for its language
  (`c`, `zig`, `as`, `rust`, `go`) and pack it into `<name>.wap`; `manifest`
  defaults to the directory's `linker.metadata`. C sources compile one object
  each with a depfile and link in the listed order, which is part of the image.
  A language whose Kconfig switch is off or whose tool is missing returns
  `None` and builds nothing.
- `pack(b, name, image, manifest, aot=None, sign=True, hostcall_abi=None,
  ext="wap")` — pack and sign an image, as `.wap` or `.wlp`; a wasm module whose manifest
  says `aot = true` is compiled by `warp_aot` (through the AOT cache, Section 8)
  and bundled with its `.warpbin`.
- `native(b, name, objs, entry, manifest=None, image_base=None, elf=None)` and
  `zig_object(b, out, root, includes, modules, implicit=(), root_deps=None)` — native ring-3
  modules: static ELF, packed without AOT. A Zig module's C declarations come
  from `translate_c(b, out, header, includes, target)` (`zig translate-c` on one
  umbrella header, for the module's target); `native_libsys_modules(b, stem,
  target)` returns the `libsys` module with its translated `libsys_c`.
- `cargo_wasm_module(b, crate, output, libs=())` — link a Cargo crate (a
  `staticlib`, listed in `CARGO_CRATES`) into the library module `output`
  NEEDING `libs`, with cargo of the pinned Rust release, offline against the
  vendor set (`cargo_vendor(b)`, target `cargo-vendor`); `pack(...,
  ext="wlp")` packs it. It never returns `None`: a tree without the toolchain
  gets an edge that fails naming what is missing, and configure warns.
- `asc_tool(b, name, source, wasm, manifest=None)` — a single-file AssemblyScript tool built
  with `asc` directly (`date`, `sched_info`).
- `install(b, dest, path)` — stage a file at `dest`, which names its volume:
  a relative path is on `/wasmos` (the ESP for the bootstrap files), an
  absolute path under `/examples/` on the examples volume, any other absolute
  path fails configure (`None` stages nothing, and neither does an
  `/examples/` destination without `WASMOS_EXAMPLES_VOLUME`; both are reported
  switched off); `kernel_blob(b, payload)` — wrap a build output as an ELF object
  for the kernel link.

---

## 8. Artifacts

**Kernel** (`src/kernel/BUILD.py`): `CORE` plus the runtime's sources (WARP
glue and vendored WARP), embedded blobs
(`chardev_client.wasm` and the ring-3 native probes), linked twice: the first
link's symbols feed `scripts/gen_kernel_kallsyms.py`, whose output links into
the final `kernel.elf`. The source lists are in link order; the image layout
follows it.

**Bootloader** (`src/boot/BUILD.py`): `boot.c` compiled with the `efi` profile
and linked by lld-link into `BOOTX64.EFI` (`BOOTAA64.EFI` on aarch64).

**SDK** (`src/libc/BUILD.py`, `src/libsys/BUILD.py`, `scripts/sdk/BUILD.py`):
`libc.a` (which carries the wasm service runtime of `src/libsys/wasm`),
`libc.wlp` and `crt1.o` in
`wasmos-sdk/sysroot/lib/wasm32-unknown-wasmos`, then `scripts/sdk_stage.py`
stages headers, the `wasmos-*` drivers, libexec, `share/` (including the CMake
toolchain file for out-of-tree app builds) and `wasmos-sdk.conf`
(`ninja -C <dir> wasmos-sdk`). Every guest module depends on the staged SDK.
`docs/toolchain.md` documents the SDK.
A shared library that calls math functions (`libvg.wlp`: `sinf`, `sqrtf`) links
the position-independent `pic/libm.a` (`sdk.libm_pic`, `src/libc/BUILD.py`) as
an input of its link edge, because `libc.wlp` exports no math functions and an
undefined `sinf` fails the link or stays an unresolved import.

**Guest modules** (`guest()`): drivers, services, utilities and examples in C,
Zig, AssemblyScript, Rust and Go. Rust and TinyGo embed the path their driver
staged sources at (beside the `-o` output), so those modules are not
byte-identical between two build directories; every other artifact is.

**Native modules** (`native()`): framebuffer, framebuffer-pci (`fbpci`) and ramfb
drivers (C),
gfx-compositor and font-service (Zig + C), net-stack (C with vendored lwIP and
mbedTLS).

**Host tools**: `make_wasmos_app` (the packer), `mkfs_wfs` (WFS formatter,
built from the driver's own layout sources), `warp_aot`.

**AOT cache** (`scripts/warp_aot_cached.py`): every AOT edge runs `warp_aot`
through a content-addressed cache in `.cache/warp_aot` of the checkout's main
working tree (gitignored, outside every build directory, and shared by every
linked worktree, like the compiler cache), so a deleted or new build directory copies the
`.warpbin` and `.warpbin.abi` of each unchanged module instead of compiling it.
The key is the SHA-256 of the module's bytes, the `warp_aot` flags
(`--link-set-member`) and the `warp_aot` binary, which carries the target
architecture, the code generator and the host-call table; a change to any of
them is a miss, and nothing ever needs clearing by hand. The edge keeps its
inputs (the image, the tool, the wrapper), so incremental builds are unchanged.
Entries are written by temporary file and rename, so parallel jobs, build
directories and worktrees may share one directory. Rust and TinyGo modules
differ between build directories (above), so theirs hit only from a build
directory at the same path.

| Variable | Effect |
|----------|--------|
| `WASMOS_AOT_CACHE_DIR` | the cache directory; set empty, the cache is off and `warp_aot` always runs |
| `WASMOS_AOT_CACHE_MAX_AGE_DAYS` | entries unused for this many days are deleted, at most once a day (default 30; `0` keeps everything) |
| `WASMOS_AOT_CACHE_VERBOSE` | `1` prints `hit` or `miss` per AOT edge |

The variables are read when the edge runs, from the environment `ninja` is
started in. `rm -rf .cache/warp_aot` is always safe.

**System image** (`scripts/system/BUILD.py`): `initfs.img` and
`initfs_config.bin` from `scripts/initfs.<arch>.toml` and the bootstrap rules
`scripts/initfs/devmgr/rules/default.<arch>.rules` (each architecture keeps a
complete set of its own; payloads are found by name in the build directory),
the system rules `scripts/system/devmgr/rules/default.<arch>.rules` installed as
`system/devmgr/rules/default.rules`, `esp/` (Section 11), `wfs.img` and `wfs_virtio.img`
(`mkfs_wfs --populate scripts/wfs`), `user.img` (`make_gpt_image.py` over
`userfs/`), `wasmos.img` (the system volume, Section 11), `examples.img` (the
examples volume, Section 11, with `WASMOS_EXAMPLES_VOLUME`), `games.img` (a WFS
volume, with `WASMOS_GAMES_IMAGE`), and `run/`
copies of the images that interactive sessions boot, so a session never mutates the fixtures the tests expect.
Every WFS image is formatted with `mkfs_wfs --sparse`: its all-zero blocks are
holes in the file, so a volume sized for headroom (`games.img` is at least
512 MiB) occupies only the storage its data needs.

**Checks**: `deps-check.stamp` runs `make_wasmos_app --check-deps` over every
`linker.metadata`; a cycle in `[deps]` fails the build.

Default targets: `kernel`, `bootloader`, `modules` (every packed module),
`esp`, `images`, `check-deps`.

---

## 9. Run and Test Targets

Every run target passes the tree's own paths to the harness (`WASMOS_ESP`,
`WASMOS_KERNEL`, `WASMOS_USERFS_IMAGE`, `WASMOS_WFS_IMAGE`,
`WASMOS_WFS_VIRTIO_IMAGE`, `WASMOS_GAMES_IMAGE`, `WASMOS_OVMF_CODE`,
`WASMOS_OVMF_VARS`, `WASMOS_QEMU_SMP_COUNT`, `WASMOS_QEMU_MEMORY`, `WASMOS_ARCH`,
`WASMOS_QEMU`), so a suite tests the
tree that launched it, on that tree's QEMU machine. Without
`WASMOS_QEMU_ACCEL` the harness picks KVM for a host-native guest with
`/dev/kvm`, HVF for an aarch64 guest on Apple Silicon, and TCG otherwise; the
interactive `run-qemu*` targets make the same choice when the tree is
generated. QEMU
targets share the tree's `esp/`; never run two at once.

| Target | What it runs |
|--------|--------------|
| `run-qemu` / `run-qemu-ui` | interactive boot, serial / display, on the `run/` image copies; the kernel-log port (a virtio console) to `syslog.log` |
| `run-qemu-3d` | as `run-qemu-ui` on the 3D-capable QEMU (`virtio-gpu-gl-pci`, `-display cocoa,gl=es` on macOS, `gtk,gl=on` on Linux); on macOS the ESP is packed into `run/esp-3d.img` (that build has no vvfat). Without such a QEMU it prints what to install |
| `fetch-qemu-gl` | download the macOS virgl QEMU `WASMOS_QEMU_GL_RELEASE` pins into `<repo>/.cache/qemu-gl` and re-run configure |
| `run-qemu-debug` | as `run-qemu`, paused with a gdb stub on `QEMU_GDB_PORT` |
| `run-qemu-test` | `scripts/qemu_halt_test.py`: boot to the CLI and halt (the pre-commit gate); `WASMOS_QEMU_TEST_TIMEOUT` sets its budget (default 120 s) |
| `run-qemu-bringup-test` | `scripts/qemu_bringup_test.py`: boot until `[test] preempt ok` appears (MMU, scheduler, timer interrupt and preemption all working), tolerating a later panic; the gate for an architecture that cannot reach the CLI yet (valid on any tree) |
| `run-qemu-cli-test` | `scripts/run_unittest_suite.py --start-dir tests` with an isolated ESP per session; `WASMOS_TEST_BATTERY` selects one battery of `tests/batteries.json` |
| `run-qemu-ui-test` | `scripts/qemu_ui_test.py` |
| `run-qemu-sched-stress-test` | `scripts/qemu_sched_stress_test.py`; needs `WASMOS_SCHED_SMP_STRESS=y` |
| `run-qemu-ring3-check`, `-ring3-threading-check`, `-ring3-fault-storm-check` | ring-3 marker tests in a tree configured with the probes |
| `run-qemu-ring3-test`, `-ring3-threading-test`, `-ring3-fault-storm-test` | configure `<dir>/ring3*` (`WASMOS_RING3_SMOKE`, `WASMOS_PM_TEST_HOOKS`, no SoundFont, the parent's architecture, `WASMOS_TRACE` and `WASMOS_TLS_CA_BUNDLE_FETCH`) and run its check |
| `strict-ring3` | `run-qemu-test` then `run-qemu-ring3-test` |
| `run-kernel-unit-tests` | every host unit suite (`tests/unit/BUILD.py`), in order, from the build directory |
| `run-fat-image-tests` | `scripts/run_fat_image_test.sh` against formatter-built FAT images (skips without a formatter) |
| `run-bochs` / `run-bochs-ui` / `run-bochs-test` | the ESP under Bochs (`scripts/run_bochs.sh`): interactive with COM1 on the terminal / with an SDL2 display / boot to the CLI and stop. Fetches and builds `WASMOS_BOCHS_COMMIT` into `.cache/bochs` on first use; x86_64 trees only; a manual check, in no battery (`docs/architecture/26-repo-map-and-validation.md`) |

Host unit tests: C/C++ test binaries are build edges (`unit-test-binaries`),
so they compile in parallel and rebuild only when an input changes; the run
target executes them, then the AssemblyScript, Go, Rust and Zig suites, and
stops at the first failure. Sanitizer builds use the platform SDK's clang on
macOS. The WARP host coroutine test builds on x86_64 hosts.

---

## 10. Quality Gates and the Compile Database

`fmt`, `fmt-check`, `lint` and `quality` run `scripts/quality.sh` with the
tools the tree resolved and `QUALITY_BUILD_DIR` set to the tree; `lint` builds
the wasmos clang-tidy plugin first and, with `RUST_ENABLE` on, fills the cargo
vendor set. The sources of a Cargo crate are formatted with `cargo fmt` and
linted with `cargo clippy -- -Dwarnings` (offline, `--locked`, for
`wasm32-unknown-unknown`) by the pinned Rust release, its own `rustc` and
`rustfmt` whatever `RUSTC` and `RUSTFMT` name (`scripts/cargo_quality.py`);
every other Rust source with `rustfmt` and `rustc`. A tree with `RUST_ENABLE`
off skips the Cargo crates, so its gates need neither cargo nor the network. Run directly, the script reads the same tool
paths from `$QUALITY_BUILD_DIR/buildgen-tools.json` (default `out/default`).

`compile_commands.json` carries every first-party source with the flags of the
build step that compiles it. Real compile edges record themselves; `b.index`
adds entries where the real compile is not a plain clang command a tool can
replay or happens only in another configuration: guest C sources (indexed with
the `wasm32` flags against the in-tree headers), C sources a Zig/Rust/Go driver
compiles, each source of a multi-source unit test (with that test's flags),
libsys entry shims, the SDK hello app, the WARP host test and the plugin.
`skills/wasmos-ide-targets` covers auditing and fixing coverage.

`lint` rewrites the database into a temporary one before running clang-tidy
(`scripts/quality.sh`): it keeps each entry's `arguments` list (re-splitting a
`command` string strips the quotes of `-D...="x"`), drops `-Werror` (the build's
compile gate, not lint's), and forces the target the file builds for, wasm32 for
first-party code built into both a host and an SDK library. `.clang-tidy`'s
`HeaderFilterRegex` matches `/(src|tests|examples|scripts)/` unanchored, so a
`libs/` header reached through such a path is diagnosed too (advisory; only
`wasmos-standalone-block` fails the gate).

`lint` compiles sources that `#embed` generated files, so a fresh tree builds
those inputs first (`exports["lint.inputs"]`, filled by `guest(..., embeds=)`).
`.github/workflows/ci.yml` builds the packer with its own compile line: a
source the packer gains in `BUILD.py` must be added there too.

### Fixed-capacity tables

`lint` runs `scripts/lint_fixed_tables.py` over every C and Zig file under
`src/`; test code is not checked, since a test's arrays size its own scenario
and one sized by a system constant stops compiling when that constant goes. It
finds each array declaration whose size names a
capacity constant (an identifier with a `MAX`, `CAP`, `LIMIT`, `SLOTS` or
`COUNT` word: `FOO_MAX`, `MAX_DISKS`, `[MAX]T`) or is a bare integer greater
than 1 (`T x[8]`, `[8]T`). Each finding, keyed by file, declared name and size
as written, is listed in exactly one of:

- `scripts/fixed_tables_allowlist.txt`: sizes something other than this code
  fixes, each entry naming that authority (a spec section, an on-disk or wire
  format, an `abi/` record or constant, a hardware layout, an enumeration);
- `scripts/fixed_tables_offenders.txt`: capacities this code chose, each entry
  naming the issue that replaces the table by a growable one (`list_t`,
  `hashmap_t`, `idtable_t`; doc 35 obligation 1).

The check fails on a finding in neither list, on an entry in both, on an entry
without its authority or issue, and on an entry that matches nothing. A new
table is therefore growable or allowlisted with its authority; the offender
list only shrinks, and whoever removes a table deletes its entry.
`lint_fixed_tables.py --list` prints every finding in entry form.

### IDE Entry Point

`configure` maintains `<srcdir>/compile_commands.json` (gitignored), a symlink
to one build directory's database, so CLion and clangd find it at the source
root. It is created when missing or dangling and otherwise left alone, so the
first configured directory keeps it; `--ide-link` re-points it at the directory
being configured, `--no-ide-link` leaves it untouched (the ring-3 shadow trees
pass it), and a regular file at that path is never replaced. The index follows
that directory's `.config`: `#if` branches and the runtime-specific kernel glue
resolve as that tree builds them.

CLion opens the source root as a compilation-database project; a project last
opened when the tree used CMake still carries CMake state in `.idea/` and fails
with `CMakeLists.txt not found`. Closing the project, removing `.idea/` and
reopening the directory loads the symlinked database instead. Enabling
auto-reload (Settings → Build, Execution, Deployment → Compilation Database)
follows its regeneration.

A compilation-database project has no build targets of its own. `.run/` holds
shared run configurations against `out/default` (CLion's *wasmos* folder):
shell configurations for the build, `run-qemu`, `run-qemu-test`,
`run-kernel-unit-tests`, `fmt-check` + `lint` and the paused `run-qemu-debug`, plus a GDB
remote-debug configuration that attaches to `localhost:1234` with
`out/default/kernel.elf` symbols once `run-qemu-debug` is waiting.

---

## 11. ESP Layout

`scripts/system/BUILD.py` writes three staging plans from one file list, and
`scripts/stage_esp.py` populates a tree from each, copying only files whose
content changed and removing every file the plan does not name (`--prune`):
`esp-plan.json` stages `esp/`, the boot loader and `BOOTSTRAP_FILES`,
`examples-plan.json` stages `examples/`, the `install()` destinations under
`/examples/` (written, with nothing staged, in a configuration without
`WASMOS_EXAMPLES_VOLUME`), and `wasmos-plan.json` stages `wasmos/`, every other
`install()` destination. The
ESP is mounted read-only at `/boot` and the harness attaches it as
`fat:<esp>` under a snapshot=on overlay, so nothing writes it at run time
([System Volumes](architecture/42-system-volumes-and-search-paths.md), step 3).

```
<dir>/esp/
├── EFI/BOOT/BOOTX64.EFI       # UEFI bootloader
├── kernel.elf                 # kernel
├── kernel.cmdline             # kernel command line (Kconfig "Boot command line")
├── initfs.img                 # boot-phase drivers and services
└── startup.nsh                # UEFI shell startup script

<dir>/wasmos/
├── apps/                      # bundled applications
└── system/
    ├── drivers/               # hardware drivers loaded by device-manager
    ├── services/              # system services
    ├── utils/                 # command-line and graphical tools
    ├── lib/                   # .wlp libraries
    ├── keys/                  # trusted public keys (PEM)
    ├── sounds/                # SoundFont and sample sounds
    ├── devices/               # created empty
    ├── devmgr/rules/          # device-manager policy (scripts/system/devmgr/rules)
    ├── keymaps/               # the switched-on layouts of scripts/system/keymaps
    ├── fonts/                 # TTF fonts for the font service
    ├── net/interfaces, net/certificates/ca-certs.pem
    └── sysinit.rc

<dir>/examples/
├── hello/                     # the language and SDK hellos
├── apps/                      # example programs, app-registry fixtures
├── probes/                    # test probes and fixtures
└── lib/                       # example and probe .wlp libraries
```

`initfs.img` holds the drivers and services needed before `/boot` and
`/wasmos` are mounted (`scripts/initfs.<arch>.toml`): the disk transports of
both (ATA and virtio-blk on x86_64, virtio-blk on aarch64), FAT and WFS; the
other hardware drivers live on `/wasmos` and are loaded by device-manager
afterwards. `kernel.cmdline` always carries
`system.volume=<WASMOS_UUID>`.

`mkfs_wfs --populate` formats `<dir>/wasmos/` into `wasmos.img` with
`WASMOS_UUID`, sized from the tree when it is built: the system volume mounted
at `/wasmos`; and `<dir>/examples/` into `examples.img` with `EXAMPLES_UUID`,
mounted at `/examples` by a uuid rule the build appends to the system rules. The TLS trust store is the CA bundle
`scripts/fetch_ca_certs.py` downloads (pinned by URL and SHA-256, cached in
`<repo>/.cache/ca-certs`) when `WASMOS_TLS_CA_BUNDLE_FETCH` is set; with it off,
the system tree carries `scripts/system/net/certificates/ca-certs.pem` when that
file exists and an empty placeholder otherwise. The FAT test fixtures are in
`userfs/` (`smoke.txt`, `large.txt`), which `scripts/make_gpt_image.py` packs
into `user.img`, mounted at `/user`.

The fonts under `system/fonts` are generated, not vendored. `scripts/fetch_fonts.py`
downloads the upstream files pinned by URL and SHA-256 in
`scripts/buildgen/font_sources.py` (the Roboto, Roboto Mono and Roboto Serif
variable fonts from `google/fonts`, and a Lucide release) once into
`<repo>/.cache/fonts`, then writes static instances of the three families,
the Lucide subset `icons.ttf` (the icons `src/libui/include/wasmos/libui_icons.h`
lists) and their licences under `system/fonts/licenses`. A first build therefore
needs network access; later builds, and other build directories of the same
checkout, read the cache.

---

## 12. Adding a Component

A component is a `BUILD.py` in its directory plus that directory in the
parent's `b.subdir(...)`:

```python
"""ata: driver guest module."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "ata", [b.src("ata.c")])
    install(b, "system/drivers/ata.wap", wap)
```

- **Multi-file module:** list every source, in link order, in `guest()`.
  Sources outside the directory are `b.root / "path"`; extra include
  directories go in `flags=[f"-I{...}"]`.
- **Async service or driver:** list `src/libsys/wasm/service_async_entry_wasm.c`
  first (see `src/services/logger/BUILD.py`).
- **Zig, AssemblyScript, Rust, Go:** `guest(..., lang="zig")` etc., listing the
  module's own sources and the `.c` shims it links
  (`src/drivers/block/virtio_blk/BUILD.py`).
- **Native ring-3 module:** compile with `b.toolchain("native")` and link with
  `native()` (`src/drivers/gpu/framebuffer/BUILD.py`,
  `src/services/gfx_compositor/BUILD.py`).
- **Boot-phase module:** name its `.wap` in `scripts/initfs.<arch>.toml` instead of
  installing it; initfs finds it by name in the build directory.
- **Host unit test:** add an entry pair to `TESTS` in `tests/unit/BUILD.py` —
  `(CC, "test_x", [*C11, ..., sources])` and `(RUN, "test_x", [])` — see
  `skills/wasmos-regression-test`.

The next `ninja` regenerates the build, compiles the module, and stages it.
