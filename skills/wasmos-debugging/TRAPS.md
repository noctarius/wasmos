# WASMOS debugging: recipes and traps

Grouped, terse. Read the group matching the symptom; `SKILL.md` has the base
playbook (markers, GDB, session hygiene).

## Reading logs

- Serial output is corrupted under load (interleaved lines, NULs): `rg -a` /
  `grep -a` for a substring, never a whole-line match.
- A scheduler livelock never panics: search for `non-ready` in the stall dump,
  not `KERNEL PANIC`.
- The kernel log is not flushed before `kpanic`. Print diagnostics on a panic
  path with `serial_printf_unlocked` (`src/kernel/ipc.c` diagnostics are the
  model). The test framework drops the syslog of a session that did not
  report it (`QemuSession._discard_unreported_syslog`,
  `scripts/qemu_test_framework.py`); to keep it, monkeypatch that method in a
  scratch wrapper script, never in the tree.
- QEMU monitor `nmi` reaches only the BSP (LINT1 is wired on the BSP only).
  "All CPUs NMI-blocked" concluded from it is a misread.

## Faults and corruption

- `#GP err=0` with a non-canonical RIP built from one 32-bit value repeated
  (`0xFF1A2233FF1A2233`) is a pixel/word fill scribbling over a kernel code
  pointer. Identify the source of the pattern (a colour, a fill constant); the
  test that happened to be running is the victim, not the cause. Kernel
  canaries look like `0xC0DEC0DEF00DFACE`; `STACK_POISON_VALUE`
  (`0xDEAD57AC...`, doc 07) fills new kernel stacks.
- Corrupted outermost-frame locals after adding an NMI/IPI source: first add a
  dispatch marker comparing the resumed context's kernel sp with the entry
  stack. A poisoned `ret=` in a backtrace is benign stale stack; poison as
  `rip=` is not.
- A corruption that reproduces only under MTTCG (multi-threaded TCG) and
  passes under single-thread-serialised TCG is a concurrency window. One green
  MTTCG run does not retire an intermittent.

## SMP and intermittent failures

- Leak/dropped-free bugs reproduce only with `-smp 4` (roughly 1 run in 3);
  single-CPU batteries hide them.
- Spawn-window races are as easy to hit on the Apple-silicon TCG host as under
  MTTCG on Linux; do not assume Linux is the better reproducer.
- Classify a crash as concurrency by running the same test at
  `scripts/qemu_halt_test.py --smp 1` and `--smp 4`; then check whether the
  faulting allocation is process-scoped.
- Host-dependent SMP-only TCG hang: reproduce with
  `WASMOS_QEMU_ACCEL=tcg WASMOS_QEMU_SMP_COUNT=4`, add `-gdb` via
  `QemuConfig.extra_args`, then `thread apply all bt`.
- Attribute a suite failure to your change: stash, reconfigure, rebuild, rerun
  the single test from the repo root. Failing on the clean tree too means
  baseline, not your change.
- A whole-matrix CI failure within about a minute is the toolchain-install
  step (runner image drift, e.g. an apt repository gone): read that step's
  log before the code.
- A flaky CI job (the scheduler stress gate is one): `gh run rerun <id>
  --failed` before attributing or reverting. A plausible frame in a trace is
  not attribution.
- CI QEMU crash cores: `core_pattern` uses `%E` (executable path), not `%e`
  (the thread name, which QEMU sets per vCPU thread). Only a hosted CI runner
  can verify it (`.github/workflows/ci.yml`); a local amd64 container cannot
  set `core_pattern`.

## Scheduler stalls

- A frozen `disp=` across stall-dump samples on a TIMED wait, while the CPUs'
  dispatch counts rise, is a lost deadline. Do not add an IPC nudge; find the
  lost deadline: a caller arming outside `sched_event_wait`,
  `g_sched_timeout_next` (`src/kernel/sched_event.c`) above a live deadline,
  or a wake path clearing the tick without waking.
- Stress-gate `ORPHAN ... orphans after completion` with every worker done is
  an oracle false positive: `dispatch_ref` is still held.
- Stale select latches: add a kernel marker where a latch is discarded, and a
  one-shot `diag_dump_threads` (`src/kernel/kpanic.c`) from `timer_poll` before
  the test timeout. The dump prints only 4 endpoints per select set.
- A supervised app that never reports READY: check process-slot reuse first;
  a reused slot can keep `require_explicit_ready` from its previous occupant.

## A/B race experiments

- Score the precursor tripwire (`[sched] init on queued`, `ghost head` in
  `src/kernel/sched_thread.c`), not the storm it causes. The comparison is
  bounded by the baseline arm, so spend boots there.
- The control arm must have the instrumentation compiled in (backport the
  tripwires report-only); without it the arm can only report 0.

## Interrupts

- Livelock diagnosis under TCG: `-d int -D log`, then
  `tail log | rg -o 'v=..'`; vector minus `IRQ_VECTOR_BASE` (32) is the IRQ
  line. Symbolize RIP with `llvm-addr2line`: `spinlock_irq_restore` at its
  `popfq` means a permanently asserted line. Control arm: drop the suspect
  device from the QEMU command line.
- An IRQ throttle or ack-deadline log line under SMP (`throttled`, doc 05
  "IRQ Line Table") names the line, not the cause. A driver that never acks
  because its thread is stranded by a scheduler race force-completes at the
  deadline, the still-asserted line re-fires and the dispatch budget trips.
  Check for a stranded or unscheduled thread (`non-ready` in the stall dump)
  before changing the IRQ path.
- Probe the aarch64 GIC MSI frame without booting: `-M virt,...,dumpdtb=f.dtb
  -accel hvf`, then `strings f.dtb`. The `msi=` machine option is absent in
  older QEMU (8.2, 10.0), so tests that need it skip.

## Profiling host-call volume

- HVF hides the ring-3 syscall cost. Set `WASMOS_QEMU_ACCEL=tcg` explicitly
  (on a Mac the default is HVF, where `-d int` logs nothing).
- Count exceptions: `QemuConfig.extra_args=("-d","int","-D",log)`. On aarch64
  an ELR of `0xa0800000xx` is the host-call stub page; stub N =
  `(ELR - 8 - 0xa080000000) / 16`, its name the Nth `LINK(...)` entry in
  `abi/generated/c/wasmos_symbols_warp.inc`. Stub index 257 is the return
  trampoline page.
- Sample guest PCs: `enable_monitor=True`, then `monitor.hmp("info registers
  -a")` from a thread. A second QMP client cannot connect.
