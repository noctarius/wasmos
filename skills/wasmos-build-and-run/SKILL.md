---
name: wasmos-build-and-run
description: Configure, build and run WASMOS QEMU/test targets via configs/*_defconfig and a build directory's .config (architecture x86_64/aarch64, single CPU vs SMP; WARP is the only WASM runtime). Explains the one-build-dir-per-config rule, how a build directory is seeded and edited, how to tell what a tree is configured as and what it actually booted, and the full run-target list. Use before running run-qemu-test / run-qemu-cli-test / run-kernel-unit-tests or when a test boots the wrong kernel.
---

# WASMOS: Build & Run Targets

## Why this exists

A build directory's `.config` selects the target architecture (x86_64 or
aarch64) and the CPU topology (single or SMP), plus the component and
diagnostic switches. The WASM runtime is always WARP (JIT/AOT): its guests run
at CPL=3 and are preempted like any other thread (see `docs/architecture/11`).

`./configure <dir> <defconfig>` copies the defconfig to `<dir>/.config` once.
After that the directory's `.config` is the only input: re-running `configure`
with a different defconfig keeps the existing file (it says so) unless
`--reseed` is given. The tracked defconfigs
`configs/<arch>_warp_{single,smp}_defconfig` are the source-of-truth
configurations CI's matrix uses; `x86_64_warp_smp` (or `aarch64_warp_smp` on an
arm64 host) is the one for day-to-day work.

## The rule: one build dir per configuration

Give each configuration its own directory, mirroring CI:

```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig
ninja -C out/warp-smp run-qemu-test
```

`*_single` vs `*_smp` selects UP vs SMP (SMP is where scheduler/IPC races
surface — prefer it for boot smokes). `scripts/run_config.sh <config> [target]`
does both steps with `out/<config>`.

## What did a build dir boot?

The load-bearing boot marker is `[subsystem] register request=WASM runtime=WARP`:
it names the runtime the kernel actually registered. `[warp-driver] ... using
AOT binary` lines show modules loaded from their bundled AOT binaries.

`.config` describes what was CONFIGURED; the ESP is what was BOOTED. Compare
them directly when it matters:

```sh
nm <dir>/kernel.elf     | grep -c warp_   # the tree's own kernel
nm <dir>/esp/kernel.elf | grep -c warp_   # what actually boots
```
The run targets pass `WASMOS_ESP` and `WASMOS_KERNEL` for their own tree to the
harness, so a suite started through a target tests that tree; the two-`nm`
check is how you prove it.

## Which architecture is a build dir?

```sh
grep ARCH <dir>/.config     # CONFIG_WASMOS_ARCH_AARCH64=y → aarch64
```
The architecture is a Kconfig choice. It selects the compiler
triples, `BOOTX64.EFI` vs `BOOTAA64.EFI`, and the QEMU machine every run target
and the harness boot (`qemu-system-aarch64 -M virt` + edk2 aarch64 firmware).
All of it comes from `ARCHES` in `scripts/buildgen/toolchains.py`.
`configs/aarch64_warp_smp_defconfig` is the arm64 tree for day-to-day work:
WARP, AOT and JIT (`warp_aot` compiles for the tree's architecture), gated by
`run-qemu-test` and the QEMU batteries like an x86_64 tree (tests that need x86
hardware or topology skip with `requires_arch`).
Batteries run on the SMP tree.
`run-qemu-bringup-test` (boot to `[test] preempt ok`) is the gate for an
architecture whose kernel cannot reach the CLI yet. An aarch64 guest runs under HVF on Apple Silicon, KVM on
an aarch64 Linux host that has it, TCG elsewhere. aarch64 has no COM2:
the kernel log is the virtio console.

## Editing a configuration

- `ninja -C <dir> menuconfig` — interactive editor on `<dir>/.config`.
- `./configure <dir> --set SYMBOL=VALUE` — set one symbol (`y`/`n` for bools),
  e.g. `--set WASMOS_SCHED_SMP_STRESS=y`.
- `./configure <dir> [<defconfig>] --fragment NAME|PATH` — merge a Kconfig
  fragment (`configs/fragments/NAME.config` or a file): onto the defconfig when
  seeding, onto the existing `.config` otherwise. Repeatable, in order, before
  `--set`. A test configuration that is a defconfig plus a few symbols is a
  fragment, not a new defconfig; give it its own build directory
  (`scripts/run_config.sh <config>+<fragment>`). configure refuses an
  assignment that does not survive Kconfig resolution (unmet dependency,
  unknown symbol) and leaves `.config` untouched.
- `./configure <dir> configs/<name>_defconfig --reseed` — back to a defconfig.
- Editing `<dir>/.config` by hand works too.

kconfiglib resolves `.config` against `Kconfig` on every regeneration, so a
symbol whose dependency is unmet (SMP without IOAPIC) is dropped rather than
half-applied. The next `ninja` regenerates and rebuilds what the change touches.

## Run / test targets

Host, no QEMU:
- `run-kernel-unit-tests` — host-native unit tests (`tests/unit/BUILD.py`).
  Runtime-independent; any tree works (CI uses `./configure out/unit`).
- `run-fat-image-tests` — fs_fat against formatter-built FAT images.

QEMU (need OVMF; **never run two in parallel** — they share `<dir>/esp/`):
- `run-qemu-test` — compile + boot + halt smoke (the default pre-commit check).
- `run-qemu-cli-test` — full CLI integration suite;
  `WASMOS_TEST_BATTERY=<name>` runs one battery of `tests/batteries.json`.
- `run-qemu-ui-test` — graphics UI smoke.
- `run-qemu` / `run-qemu-ui` — interactive serial / graphics boot.
- `run-qemu-3d` — `run-qemu-ui` on a virgl QEMU with `virtio-gpu-gl-pci` (3D
  work); `fetch-qemu-gl` fetches the pinned macOS build into `.cache/qemu-gl`.
  configure says which QEMU it found. That macOS build has no vvfat: the ESP is
  attached as the packed image `run/esp-3d.img` under a snapshot=on overlay.
  Every other target attaches the ESP as `fat:<esp>` (read-only; `/boot`
  mounts read-only, docs/architecture/42-system-volumes-and-search-paths.md).
- `run-qemu-debug` — paused QEMU + GDB stub on `QEMU_GDB_PORT` (default 1234).
  The kernel is `-O2` unless the tree selects another
  `WASMOS_KERNEL_OPT_*` level; set `WASMOS_KERNEL_OPT_O0=y` for line-by-line
  stepping (`skills/wasmos-debugging`).
- `run-qemu-sched-stress-test` — SMP scheduler stress; needs
  `WASMOS_SCHED_SMP_STRESS=y`.
- `run-qemu-ring3-test` / `-ring3-threading-test` / `-ring3-fault-storm-test` —
  ring-3 marker tests. Each configures its **own tree** under `<dir>/ring3*/`
  (WARP from `configs/wasmos_defconfig`, `WASMOS_RING3_SMOKE`,
  `WASMOS_PM_TEST_HOOKS`, the parent's `WASMOS_TRACE`) and runs its
  `run-qemu-ring3*-check` there. The fault-storm check reads the kernel log on
  COM2, so it runs on x86_64 only.
- `strict-ring3` — `run-qemu-test` + `run-qemu-ring3-test` in sequence.

## Pre-commit checklist for a runtime-affecting change

Boot a WARP tree, then run the unit tests:
```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig && ninja -C out/warp-smp run-qemu-test
ninja -C out/warp-smp run-kernel-unit-tests
```
A kernel change boots both architectures; state which you ran.

## Gotchas

- WARP boot smokes are timing-sensitive and can **flake** (a near-complete boot
  that misses `halt`/`[calculator] ready` before the timeout). Re-run once on the
  same dir before treating a single failure as a regression; capture the **full**
  log (don't pipe through `tail`, which truncates the QEMU output).
- CI forces software emulation: `WASMOS_QEMU_ACCEL=tcg` (wasmos is only
  validated under TCG; KVM breaks the bootloader→kernel handoff), and
  `WASMOS_QEMU_TEST_TIMEOUT` sets `run-qemu-test`'s budget. Set these to
  reproduce CI locally.
- ESP staleness: the Python runners boot `<dir>/esp/kernel.elf`, staged by the
  build. Run `ninja -C <dir>` before running a Python test directly, and point
  it at the tree with `WASMOS_ESP` / `WASMOS_KERNEL` (the targets set both).
- Use LLVM `clang`, not AppleClang: `./configure <dir> ... --clang=/opt/homebrew/opt/llvm/bin/clang`.
- `./configure` on a new directory repoints the repo-root
  `compile_commands.json` symlink (what CLion/clangd index) at that tree.
  Point it back (`ln -sfn out/<dir>/compile_commands.json compile_commands.json`)
  after configuring a scratch tree.
- A loaded host makes x86 TCG boots miss their deadlines while the guest still
  prints. Check `uptime` and for leftover `qemu-system-*` processes (kill only
  ones you started) before trusting a failure
  (`skills/wasmos-integration-test`, "Diagnosing a failure").
- Quality gates run through the targets (`fmt-check`, `lint`, or `quality`):
  they pass the toolchain the tree resolved, and `lint` builds the wasmos
  clang-tidy plugin that holds the `wasmos-*` checks. `scripts/quality.sh`
  invoked directly reads tool paths from `<dir>/buildgen-tools.json`
  (`QUALITY_BUILD_DIR`, default `out/default`); without the built plugin it
  warns and runs a weaker lint, a warning that is easy to miss.
- `fmt-check` reads the working tree: a formatter run can leave uncommitted
  changes that the check then passes. Check `git status` before committing.
- CI-only failures that a macOS tree cannot show: glibc hides `strcasecmp`
  under `-std=c11`, and `c_char` is `u8` on aarch64 Linux (Rust FFI).
- aarch64 HVF has real weak memory ordering and TCG does not: an SMP
  ordering bug can pass every TCG run. Gate aarch64 SMP work on HVF.
- A new boot service shifts TCG timing and exposes latent races. Reproduce a
  CI-only aarch64 failure with `WASMOS_QEMU_ACCEL=tcg
  WASMOS_TEST_TIMEOUT_SCALE=3`; isolate one service with
  `./configure <dir> --set WASMOS_SVC_<X>=n`.
- Boot-critical changes (loader, sysinit order, class discovery) are verified
  on a true clean build through the real target; a partial rebuild or manual
  staging into `esp/` can hide a missing install.
- Ninja "premature end of file": delete `<dir>/.ninja_deps` and
  `<dir>/.ninja_log` once; the next run rebuilds them.
- A package that moved leaves its old copy in `<dir>/esp` and the test boots
  the stale one: `rm -rf <dir>/esp <dir>/esp.stamp`, rebuild, then test.
- Running one Python QEMU test directly needs the run target's whole
  environment (`WASMOS_ARCH`, `WASMOS_QEMU`, firmware, ESP, kernel, images,
  SMP, memory). Take it from `ninja -C <dir> -t commands run-qemu-cli-test`.
  `WASMOS_KERNEL` alone boots the wrong firmware on aarch64: the firmware is
  `edk2-aarch64-code.fd`, while `buildgen-tools.json`'s `ovmf-code` is the x86
  one.
- aarch64's `-boot menu=on,splash-time=0` (`scripts/buildgen/toolchains.py`)
  removes edk2's 5 s boot-manager wait; an aarch64 QEMU command built by hand
  without it boots 5 s slower and can miss a tight deadline.
- Removing a Kconfig symbol: `build_config_enabled("SYM")` is False for a
  symbol that no longer exists, so every test gated by `requires_option` on it
  skips silently. `rg` `tests/` for the symbol in the same change.
- A pure file move is verified by hashing `esp/` and the initfs before and
  after: they must match. `kernel.elf` differs only in DWARF; build both sides
  from the same directory path for any artifact that embeds paths.
