---
name: wasmos-integration-test
description: Add or change a QEMU integration test under tests/ and assign it to a test battery. Covers the QemuSession framework (boot, expect, send, timeouts), the tests/batteries.json manifest that partitions the suite across CI runners, running one battery locally, the --verify-batteries completeness gate, and how a battery becomes a CI job. Use when adding a file under tests/, when a test needs different QEMU options, or when the battery layout changes.
---

# WASMOS Integration Test

## Overview

An integration test boots the real system under QEMU and drives it through the
serial console. It lives in `tests/test_<name>.py`, uses `QemuSession` from
`scripts/qemu_test_framework.py`, and **must** be assigned to a battery in
`tests/batteries.json`.

Unit tests are a different thing and live elsewhere: C kernel tests under
`tests/unit/` run via `ninja -C out/<dir> run-kernel-unit-tests` and boot
nothing.

## The battery system

The suite is partitioned by subsystem into **batteries**, and a QEMU battery
runs once PER RUNTIME CONFIGURATION of each architecture — so a CI runner is a
(battery, runtime) cell, not a battery:

| Battery | What it covers | Runtimes |
| --- | --- | --- |
| `boot-and-init` | Boot chain, firmware tables, init, device manager | WARP |
| `cli-and-logs` | CLI and scripts, dmesg, logger, kernel log port | WARP |
| `processes-and-faults` | Spawn, entry, teardown, ring-3 native, fault and panic reports | WARP |
| `packages` | Package verification and install, app registry and catalog | WARP |
| `package-trust` | Signed packages, keyring, trust store | WARP |
| `supervisor` | Service supervisor | WARP |
| `scheduler` | Scheduler, preemption, FP state, sleep, process churn | WARP |
| `smp-and-ipc` | IPC wakeup, lsipc, threading, timers, TLB shootdowns, work stealing | WARP |
| `memory-and-transfers` | Linear memory, physical maps, transfer buffers, host-call bounds | WARP |
| `networking` | Sockets and protocols: TCP, UDP, HTTP(S), name resolution | WARP |
| `net-stack` | virtio-net driver, link, addresses, ARP, DHCP, DNS config | WARP |
| `display` | Display drivers, compositor, framebuffer gate | WARP |
| `graphical-apps` | Doom, Explorer, the Vello animation | WARP |
| `fonts-and-surfaces` | Font service, window surfaces | WARP |
| `input-and-terminal` | Hardware input routing, graphical terminal | WARP |
| `workbench` | Workbench launcher, libui input, app assets | WARP |
| `desktop` | Desktop shell, windows, Spaces, file chooser | WARP |
| `virtual-terminals` | Console ownership, virtual terminals, serial binding | WARP |
| `filesystem` | Filesystem services, open files, FAT shutdown, sysfs | WARP |
| `vfs-mounts` | VFS root and mount table | WARP |
| `wfs-and-symlinks` | WFS format/check/mount/shutdown, symlinks | WARP |
| `block-devices` | ATA and virtio-blk drivers, block-buffer authority | WARP |
| `partitions-and-volumes` | Partition manager, volume manager | WARP |
| `audio` | Audio service, pcm drivers, play | WARP |
| `language-runtimes` | One guest per supported source language, SDK guests | WARP |
| `native-libraries` | Native-backed shared libraries, dlopen | WARP |
| `runtime-and-dylink` | WARP AOT, host-call binding, atomics, dynamic linking | WARP |
| `host-tools` | Host tools only — boots nothing, needs no emulation | (host) |

`tests/batteries.json` is the single source for EVERY axis — the `batteries`
list and the `arches` list, where each architecture names the `runtimes` its
QEMU batteries run under, each a bare defconfig name. Two consumers read it
and neither enumerates any axis itself:

- `scripts/run_unittest_suite.py` selects which files to run; its `--matrix`
  mode emits the cells (one per QEMU battery per (arch, runtime), one per
  host battery).
- `.github/workflows/ci.yml` consumes exactly those outputs.

**Runtimes.** Every QEMU battery runs under every runtime listed for an
architecture; today that is the WARP SMP configuration of each.
`--verify-batteries` refuses a runtime that is not a bare defconfig name, one
without its `configs/<defconfig>_defconfig` or of another architecture, and an
unknown battery key (`tests/test_battery_matrix.py` pins these rules).

A third list, `hosts`, names the machines builds and host tests run ON
(x86_64-linux, aarch64-linux, aarch64-darwin) and the CI runner of each that
has one; `--host-matrix` feeds CI's kernel unit-test job with the hosts that
have a runner. aarch64-darwin has none (macOS runners are scarce and slow) and
is tested locally.

CI builds each configuration's tree once (`prebuilt-tree` in `ci.yml`) and every
battery job runs from it through `scripts/ci_battery_handoff.py` with
`WASMOS_TEST_PREBUILT=1`, without a toolchain. A test that needs the build
toolchain at run time skips there and runs in a job that has one instead
(`test_ring3_smoke_target`, in the `defconfig` job). A test that needs a build
output uses `requires_build_output` / `skip_unless_built`, never a bare
`skipUnless(os.path.isfile(...))`: on a prebuilt tree a missing output then
FAILS instead of silently dropping the test. Skips for a configuration
(`requires_option`, `requires_package`) or the environment (no display, an
accelerator without GICv2) stay skips.

A fourth list, `self_hosted`, names the (battery, runtime) cells that run on
the self-hosted arm64 runners (Raspberry Pi 4) under KVM with a GICv2 guest;
it is empty until those runners serve KVM (#747). A fork's pull request runs
those cells on a hosted runner. `--verify-batteries` refuses an entry that
names no aarch64 cell.

Add a battery, a runtime, an architecture or a host there and the runners appear;
nothing else needs editing. The harness boots the architecture the tree was
configured for (`WASMOS_ARCH`, set by the run targets); `QemuConfig.arch`
overrides it, and `klog_port="com2"` is x86_64-only (QEMU virt has one UART).

**The runtime assertion.** A cell ASSERTS the runtime it claims, by grepping the booted
kernel's `[subsystem] register request=WASM runtime=...` marker rather than
trusting the configure step — a build directory's `.config` is seeded once and
keeps whatever runtime it was seeded with (or later edited to), and an ESP can
serve a kernel older than the tree it was built from.

Batteries are **semantic, not duration-balanced** — sizes differ and the
largest sets the critical path, deliberately. Each is sized to about 10
minutes for its aarch64 TCG cell; one that outgrows that is split along a
subsystem seam, never into i-of-N shards. A red job named `networking`
says what broke without opening a log, and membership stays stable as tests are
added, so a battery's history stays comparable run to run. An i-of-N shard has
neither property: adding one test reshuffles every partition.

### The rule that matters

> Every file under `tests/` belongs to **exactly one** battery.

A named battery does not cover new files by construction the way a numeric shard
does, so a test assigned to nothing would simply never run and no one would
notice. `--verify-batteries` is what prevents that, and it runs in the quality
gate:

```sh
python3 scripts/run_unittest_suite.py --verify-batteries
```

It fails if a discovered file is in no battery, in two batteries, or if the
manifest lists a file that does not exist.

## Step 1: Write the test

```python
import unittest
from scripts.qemu_test_framework import QemuSession, default_config, default_kernel_path

class MyFeatureTest(unittest.TestCase):
    """One line saying what this proves — it is what a reader sees when it fails."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=150)
        cls.session.start()
        if not cls.session.expect(b"wamos> ", timeout_s=120):
            cls.session.close()
            raise RuntimeError("CLI prompt not reached")

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_my_feature(self) -> None:
        assert self.session is not None
        self.session.send("spawn /apps/my_app")
        self.assertTrue(
            self.session.expect(b"[my-app] ready", timeout_s=30),
            "my_app did not reach ready — <what that implies is broken>",
        )
```

Points that repeatedly matter:

- **Assert on markers the guest prints**, never on timing. `expect()` returns
  False on timeout; give the assertion a message naming what the absence implies,
  because that message is the whole failure report in CI.
- **The first `wamos> ` is handled for you.** It does not mean the CLI is usable
  -- services keep starting behind it, the serial driver that carries your
  keystrokes among them -- so on the first prompt match `expect()` probes the
  console (types a word without Enter, waits for the shell to echo it, erases
  it) and reports the prompt found only once the echo arrives. Later matches do
  not probe, since those are a command completing. You do not need to call
  `settle()` yourself; it is public for a test with an unusual boot.
  Readiness is deliberately an echo, NOT a prompt and NOT console silence: the
  vt repaints the prompt after every log line, so a prompt arrives while typed
  keys still wait for the serial driver; and a system running the gfx demos or
  a vt never goes quiet.
- **Do not raise a timeout to fix a CI-only failure.** `WASMOS_TEST_TIMEOUT_SCALE`
  multiplies every deadline and CI sets it to 3 under TCG (2 for the KVM
  cells on the self-hosted runners), so a slow runner is already
  accounted for. A test that still times out is telling you something.
- **Boot once per class** (`setUpClass`), not per test. A boot is seconds.
- **`force_stop()` then `close()`** in teardown, or a stray QEMU outlives the run.
- Serial output interleaves from several processes, so ordering between two
  different components' lines is not guaranteed — match each independently.
- A test that needs no NIC should set `WASMOS_QEMU_NIC_MODEL=none`; one that
  needs it must NOT (see `test_virtio_net_notify_e2e`).
- **Anchor a log needle to its unit.** A bare `"; restart 1 in "` matched
  another test's unit in the same session; `"[supervisor] sv-x ended"` cannot.
- **Read a table by the shape of its rows, not by word count.** The console is
  shared, so another process's line can land between `svc list` rows; a
  five-word log line parsed as a row becomes a phantom unit. Match the row
  (`tests/test_supervisor.py` `_list_rows`).
- **`session.buf` grows only while the session pumps.** `time.sleep()` and then
  reading `buf` sees nothing new. Wait with `expect_from(mark, ...)`, or
  `send_command(cmd)` and search from the offset it returns.
- **Give a spawn-heavy test a boot of its own.** At most 48 wasm processes run
  at once (the kernel linear-memory slots, #182).
  A test that would push a shared session past it fails the tests after it, not
  itself (`SupervisorTableTests`).

### Naming disks

The harness's disks differ by architecture -- ATA on x86_64, virtio-blk on
aarch64 -- but have the same shape: an MBR boot disk (the ESP), a GPT `/user`
disk and a raw WFS disk mounted at `/wfs`. Name them through
`storage_layout()` (`scripts/qemu_test_framework.py`: `boot_disk`,
`user_disk`, `wfs_disk`, their units and `driver`), never as `block:ata:N`
literals. A disk the test adds gets a pinned slot (`addr=0x5.0`) and is named
by it -- a virtio-blk unit is `(slot << 3) | function` -- never found as "the"
virtio disk or "the one" `virtio_blk@` unit: on aarch64 there are several.
Slots 5, 6 and 7 are taken by existing tests, 8 by the games disk; 0x4,
0x18 (the examples volume `examples.img`), 0x19 (the system volume
`wasmos.img`, both on every architecture) and 0x1a..0x1e by the harness and
its console and input devices. A test that runs an example or probe right after
the prompt needs no wait of its own: `require_prompt` waits for `/examples`
when the image is attached.

### When the subject can be switched off

A component the configuration can leave out (`docs/BUILD_SYSTEM.md` Section 7)
is absent, not broken. `session.send(...)`/`send_command(...)` skip the running
test by themselves when the command runs a switched-off package (its first word
through the CLI's PATH, or a `/wasmos/...` or `/examples/...` path). A test that
waits for a service or reads a package's output without running it declares it:
`@requires_package("system/services/audio.wap", ...)` on the class or method,
with an absolute path for a package on the examples volume
(`"/examples/probes/aotfat.wap"`). Both read the tree's `wasmos-plan.json` and
`examples-plan.json`, so a package missing for any other reason still fails.

## Step 2: Assign it to a battery

Add the filename to the right battery's `files` list in `tests/batteries.json`,
keeping the list sorted. If it fits no battery, add one — `name`, `description`,
`needs_qemu`, `files` — and CI picks it up automatically.

Set `needs_qemu: false` only if the test boots nothing. Those run on a fast job
that installs nothing — no emulation toolchain, and no `./configure` either,
since `configure` resolves the cross toolchain and fails on `llvm-objcopy` long
before it reaches a host tool. The `host-tools` job compiles what it needs
with `cc` directly, which works only because `scripts/make_wasmos_app.c` includes
nothing but libc. A host test whose tool needs the real build does not belong in
that battery.

Then verify, before running anything expensive:

```sh
python3 scripts/run_unittest_suite.py --verify-batteries
```

## Step 3: Run it

```sh
# one file, fastest iteration (after `ninja -C out/<dir>` has staged the ESP)
WASMOS_ESP=out/<dir>/esp WASMOS_KERNEL=out/<dir>/kernel.elf \
  python3 -m unittest tests.test_my_feature

# the battery it belongs to
WASMOS_TEST_BATTERY=filesystem ninja -C out/<dir> run-qemu-cli-test

# everything (what CI runs, split across runners)
ninja -C out/<dir> run-qemu-cli-test
```

To run a module by hand with exactly the target's environment, take it from
the tree's own `run-qemu-cli-test` line in `out/<dir>/build.ninja` (the
`cmd = cd ... && VAR=... python ...` line): it names the architecture, the
firmware, every disk image and the SMP count for that tree.

`run-qemu-cli-test` brings `out/<dir>/esp` and the disk images up to date,
exports the `WASMOS_ESP` / `WASMOS_KERNEL` / image / OVMF / SMP environment the
framework reads (`scripts/system/BUILD.py`). Every session boots the shared,
read-only ESP (the bootstrap set only; system files are on `/wasmos`, and a
test that changes them sets `volume_prepare`). Run outside it, a test falls back to the
`build/...` defaults in `scripts/qemu_test_framework.py`, so a direct
`python3 -m unittest` or `python3 scripts/run_unittest_suite.py --battery <name>`
needs those variables pointed at `out/<dir>`. The target honours
`WASMOS_TEST_BATTERY`, which is how CI runs one battery per runner without
duplicating the ESP staging.

**Never run two QEMU integration targets at once.** They share a mutable
`out/<dir>/esp` and disk images, and parallel runs produce flaky failures like `Error deleting` and
corrupted boot config. Batteries are safe in CI only because each runner has its
own filesystem — that is a cross-machine property, not a licence to parallelise
locally.

## Step 4: Check it before committing

```sh
python3 scripts/run_unittest_suite.py --verify-batteries
WASMOS_TEST_BATTERY=<its battery> ninja -C out/<dir> run-qemu-cli-test
ninja -C out/<dir> run-qemu-test   # boot gate, always
```

Trap list: read `TRAPS.md` in this directory before writing or debugging a test
that touches storage, mounts, graphics, audio, networking, the host-tools
battery, or CI triage.

## Known flaky tests

A test that fails intermittently for a tracked reason is marked with its issue:

```python
from qemu_test_framework import flaky

@flaky(issue=424)           # on a test method, or on the whole class
def test_the_close_button_ends_the_session(self): ...
```

The marker changes nothing about how the test runs -- no retry, no skip; it
fails as any test does. CI reads it afterwards:

- The battery step runs the tests through `scripts/unittest_results.py`
  (selected by `WASMOS_TEST_RESULTS=<file>`), which records every test's
  outcome and marker as JSON beside unittest's usual output.
- `scripts/ci_test_report.py` reads that file and decides the job: a marked
  test's failure is a yellow warning annotation naming its issue and does not
  fail the job; any other failure is a red error that does; a missing results
  file, or a failed test step with no failing test recorded (a build or
  harness breakage), is red too. The job summary lists both kinds.

A marker turns ANY failure of that test yellow -- an assertion, an error, a
failing `setUpClass` that takes the whole class down -- so a real regression in
a marked test shows as a warning. A class marker covers that class only, not
its subclasses; a subtest carries its test's marker. A QEMU crash fails the job
whatever the marker says.

A marker names an OPEN issue, and goes in the change that fixes that issue.
It is never a way to quiet a test you have not filed: a new failure gets its
issue first. Marked failures stay visible on every run, so they are evidence
for the issue, not noise to ignore.

## Diagnosing a failure

- Serial output is not always clean; `grep -a` rather than `grep`.
- **A stray `F` inside a serial line of a CI log is a failing test, not
  corruption.** The runner's unittest progress markers (`.` pass, `F` fail,
  `E` error, `s` skip) share the log stream with the guest's serial output, so
  `[sv-probe] intx-before entropy Fok` means a test failed at the moment
  `entropy ` had arrived and `ok` had not. Find the test that failed at that
  timestamp and ask what it had read so far; the test's own capture buffer
  never contains the marker.
- **Match a whole line, never a prefix followed by a check.** Expecting the
  prefix of a line and then testing the buffer for its ending races the rest
  of the line on a slow runner. Wait for the line's end -- `expect_from`
  takes a compiled bytes regex, e.g. `rb"... entropy [^\r\n]*\r?\n"` -- and
  only then inspect it (`_entropy` in `tests/test_supervisor.py`).
- **A timed-out `expect` dumps every process's wait state** (`=== [stall-dump]`,
  `QemuSession.dump_stall_state`). Read it before adding markers: it is what
  found both process-manager <-> fs-manager wait cycles.
- **A loaded host stalls x86 boots.** Under TCG, every boot of a run can time
  out before the prompt while the guest is still printing (`[stall-dump]`
  shows live progress, not a wait cycle). Check `uptime` and for stray
  `qemu-system-*` processes before reading it as a regression; aarch64 under
  HVF is far less sensitive.
- **A test that mutates the filesystem must clean up first, not after.** The ESP
  persists between local runs, so a test that creates something and leaves it
  passes once and fails forever after, while CI's fresh ESP passes every time --
  which reads as flakiness. `fs_write_smoke` had exactly this: it removes its
  directory before creating it.
- A test that passes locally and fails in CI is usually timing: CI is Linux
  MTTCG with SMP, local macOS is often `thread=single`, which masks
  memory-ordering races (see `skills/wasmos-build-and-run`).
- Before concluding a failure is pre-existing, build the baseline commit in a
  **separate git worktree** and run the same test there. Do not use `git stash`
  in this repository.
- Pull the CI log directly rather than guessing:
  `gh api repos/noctarius/wasmos/actions/jobs/<id>/logs`

## Files

- `tests/batteries.json` — the manifest; single source for runner and CI
- `scripts/run_unittest_suite.py` — `--battery`, `--list-batteries`, `--matrix`,
  `--verify-batteries`; `WASMOS_TEST_RESULTS` for a results file
- `scripts/unittest_results.py` — the recording runner (JSON results)
- `scripts/ci_test_report.py` — annotations and the job verdict from results
- `scripts/qemu_test_framework.py` — `QemuSession`, `default_config`, `flaky`
- `.github/workflows/ci.yml` — `batteries` job resolves the matrix; `host-tests`
  and `integration-tests` consume it
