# Regression-test traps

Read before writing a host unit test or a red-first reproduction. Each entry is
a failure mode that has already cost a wrong conclusion.

## Test design

- **Extract the buggy arithmetic verbatim.** When a bug sits in a computation
  buried in a larger function, move it unchanged into a helper and test the
  helper: the test then fails on exactly the defect cases. A test that passes
  first try is unproven until a mutation (revert the fix, flip the operator)
  turns it red.
- **Mutation-check every new test, and reach every survivor.** If every case
  primes the same state, none tests the unprimed path; a mutant that survives
  means an input class the tests never produce.
- **Construct only states production can produce.** A test that builds the
  state under test by hand must be checked against the real producer; a state
  the code never reaches proves nothing.
- **A refusal test asserts the command's own reply**, not the downstream
  listing: the listing is unchanged for many unrelated reasons.
- **A use-after-free test can pass by coincidence.** The page-frame allocator
  reuses the just-freed frame (LIFO), so a stale pointer reads the right data.
  Keep the first buffer owned so the second allocation gets different frames.
- **Crash and recovery tests model the crash as a stopped device.** Use the
  stub's stop-after-N-requests knob (`wfs_stub_stop_after`), sweep N over every
  request of the operation, and remount with a cold cache. Never hand-build a
  journal or log image: the test would encode the author's idea of the format.
- **Verify a codec against a reference implementation's output**
  (`tests/unit/test_tinyvg.c` uses vendored renderer fixtures) and include
  one-bit negative controls, so a pass is not vacuous.
- **Firmware-touching boot logic** (loader allocations) is extracted into a
  header-only helper taking `EFI_BOOT_SERVICES*`, host-tested against fake
  firmware functions declared `EFIAPI` (`tests/unit/test_efi_loader_alloc.c`),
  and shown red by stubbing the fix.

## Host unit suites

- **Gate exit status is lost through a pipe.** `ninja ... | tail` reports the
  pipe's status. Read the target's own status (`set -o pipefail`, or redirect to
  a file). `lint`'s only fatal check is `wasmos-standalone-block`
  (`WarningsAsErrors` in `.clang-tidy`); every other finding is advisory, so a
  green `lint` does not mean clean output.
- **Module-static scheduler state leaks between cases.** `g_sched_timeout_next`
  (`src/kernel/sched_event.c`) is file-static: a case that leaves a deadline
  armed poisons the next one under shuffled order. After touching it, sweep
  `WASMOS_TEST_SEED=1..N`.
- **Stub conflicts.** A link that includes `ipc_future_wasm.c` needs one
  `wasmos_sched_yield` definition; the suites that already define one
  (`tests/unit/fs_chan_host.c`, `stubs_wasm_loop_ipc.c`, ...) cannot be combined
  with a second. A stub that waits must check the queue before waiting, and a
  fake writes message words in raw C order.
- **Suites that compile `syscall.c`** need `HOST_ARCH_DEFS` and `HOST_WARP_JMP`
  (`tests/unit/BUILD.py`; `__builtin_longjmp` is absent on arm64 hosts) plus
  stubs for `warp_ring3_dispatch`, `warp_r3_memory_helper` and
  `g_host_cpu_local`.
- **The `kmem` page path and `pfa_alloc_pages` do not run on the host** (no
  physical-to-virtual base; no usable frame): test the slab path or a stub.
- **`-ftrivial-auto-var-init=pattern`** on a suite's compile line reproduces
  uninitialized-variable bugs that a layout change exposes (`zero` hides them).
- **ThreadSanitizer NMI tests** (`tests/unit/test_tlb_shootdown.c`): every
  stand-in NMI delivery goes through `take_signal()` holding that CPU's
  `g_nmi_lock`, as hardware takes one NMI at a time. A rare TSan race shows up
  by putting `pause_us(20000)` in the race window of a scratch copy.
- **Go and AssemblyScript suites are steps of `run-kernel-unit-tests`.** A
  targeted `ninja` target does not run them, so it "passes" a mutant they would
  catch; run the whole target.
- **x86 WARP host tests crash under Rosetta** even at baseline; verify x86
  WARP behavior in QEMU. On x86 a WARP host build raises an integer
  divide-by-zero through a SIGFPE handler that claims only the entered
  runtime's code, so a cross-instance host trap test uses `unreachable`.

## Zig and wasm32

- **A Zig test that loops on `flush` with zero room spins forever** and looks
  hung; give the stub room or bound the loop.
- **Overflow bugs that exist only at 32-bit `usize`** need
  `zig test -target wasm32-wasi` run under node (`run_wasi.mjs`); the host run
  cannot see them.
- **macOS host `zig test`** needs `-target aarch64-macos.15.0` and `-lSystem`;
  `tests/unit/BUILD.py` supplies both, so run Zig suites through the target.
