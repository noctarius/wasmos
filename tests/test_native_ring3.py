"""A native `.wap` service runs in ring 3 / EL0 (#175, docs/architecture/11-
ring3-isolation-and-separation.md, "Native Service Isolation").

The subject is examples/r3probe.wap (examples/c/native_ring3_probe), a native
service built for the ring-3 loader: its `initialize` receives the
wasmos_driver_api_t that the libsys_native start file builds from the
system-call wrappers, and its argument selects what it does.

- A fault in it ends that process FAULTED (-11) and nothing else: the shell
  answers afterwards and the probe starts again.
- Through the table it reaches every family of native call, and a context id
  it names that is not its own changes nothing.
- The anonymous memory it maps is given back when it exits.
- Its vector registers and FP control registers come back unchanged from a
  page fault the kernel resolves and from a system call.
- /sys/proc/<pid>/ring reads 3 for it and 0 for the same probe built for the
  ring-0 loader (examples/r0probe.wap), which the ring-0 loader runs until
  #175 removes it.
- An entry that refuses the API version (returns -2) ends the process
  START_FAILED with WASMOS_ERR_DRIVER_ABI_MISMATCH, as a refused ring-0 start
  does.
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
PROBE = "/examples/probes/r3probe.wap"
FAULT_MODES = ("fault-unmapped", "fault-kernel", "fault-null")
API_STEPS = (
    "abi",
    "spawn_info",
    "endpoint",
    "forged_ctx",
    "ipc",
    "select",
    "ipc_wait",
    "vm_map",
    "xfer_acquire",
    "xfer_borrow",
    "xfer_release",
    "peer_await",
    "ids",
)
STATUS = re.compile(rb"status=(-?\d+)\.")
FREE_LINE = re.compile(rb"free:\s+(\d+) (B|KB|MB|GB)")
UNIT_BYTES = {b"B": 1, b"KB": 1 << 10, b"MB": 1 << 20, b"GB": 1 << 30}
# The hold lines are matched to their line end: the pid is read only once all
# of its digits have arrived.
# Regression: #986 -- the unanchored pattern matched "hold pid=7" while the
# probe was still printing "hold pid=79", and the test read /sys/proc/7.
HOLD = re.compile(rb"\[r3probe\] hold pid=(\d+)\r?\n")
R0_PROBE = "/examples/probes/r0probe.wap"
R0_HOLD = re.compile(rb"\[r0probe\] hold pid=(\d+)\r?\n")
# WASMOS_ERR_DRIVER_ABI_MISMATCH: -((WASMOS_ERR_DOMAIN_DRIVER 7 << 16) | 8)
# (abi/errors.yaml).
ABI_MISMATCH = -((7 << 16) | 8)
ABI_UNIT = "r3abi"
LAST_END = re.compile(rb"last end: ([a-z -]+?) \(status (-?\d+)\)")
# The probe's `mem` mode maps and touches 8 MiB and exits without unmapping,
# from an image with 1 MiB of .bss on a stack it touches 768 KiB of. MEM_RUNS
# of them keep 64 MiB when the exit does not free the mapping, 8 MiB when it
# does not free the image, and 6 MiB when it does not free the stack; each is
# above the slack, which absorbs sysinfo's whole-MB truncation and what the
# session keeps meanwhile.
MEM_RUNS = 8
MEM_SLACK_BYTES = 4 << 20


@requires_package("/examples/probes/r3probe.wap")
class NativeRing3Test(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            try:
                cls.session.send("halt")
            except Exception:
                pass
            cls.session.close()

    def _run(self, cmd: str, timeout_s: int = 60) -> bytes:
        """Send `cmd` and return what it printed before the next prompt's line
        (the prompt is `<cwd> wamos> `)."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"no prompt after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
                f"--- kernel log ---\n{self.session.syslog_tail(8192)}\n"
            )
        out = bytes(self.session.buf[start:])
        out = out[: out.index(PROMPT)]
        return out[: out.rfind(b"\n") + 1].replace(b"\r\n", b"\n")

    def _status(self) -> int:
        """The exit status of the last foreground command, as $? holds it."""
        out = self._run("echo status=${?}.")
        match = STATUS.search(out)
        self.assertIsNotNone(match, f"no status in {out!r}")
        return int(match.group(1))

    def _probe(self, mode: str) -> tuple:
        """Run the probe in the foreground with `mode`: what it printed and
        its exit status."""
        out = self._run(f"{PROBE} {mode}")
        return out, self._status()

    def _value(self, path: str) -> bytes:
        """What `cat path` printed, without the log lines sharing the console."""
        out = self._run(f"cat {path}")
        lines = [ln for ln in out.split(b"\n") if ln and not ln.startswith(b"[")]
        return lines[-1].strip() if lines else b""

    def _free_bytes(self) -> int:
        out = self._run("sysinfo")
        match = FREE_LINE.search(out)
        self.assertIsNotNone(match, f"sysinfo printed no free line: {out!r}")
        return int(match.group(1)) * UNIT_BYTES[match.group(2)]

    def test_a_a_fault_ends_only_the_process(self):
        """Regression: #760

        A load from NULL, a load from the kernel half and a store to an
        unmapped user address each end the probe FAULTED (-11). The kernel
        lives on: the shell answers and the probe starts again. With the
        image run by the ring-0 loader the same accesses are kernel-mode
        faults, and the kernel panics.
        """
        for mode in FAULT_MODES:
            out, status = self._probe(mode)
            self.assertIn(f"[r3probe] {mode}".encode(), out, f"{mode} did not run")
            self.assertNotIn(b"[r3probe] survived", out, f"{mode} did not fault")
            self.assertEqual(status, -11, f"{mode}: exit status\n{out!r}")
        self.assertIn(b"still-alive", self._run("echo still-alive"))
        out, status = self._probe("api")
        self.assertIn(
            b"[r3probe] api done", out, f"the probe did not run again\n{out!r}"
        )
        self.assertEqual(status, 0)

    def test_b_the_api_table_reaches_every_call_family(self):
        """The start file's table answers every step of the walk, and a
        context id that is not the caller's neither drains nor forges."""
        out, status = self._probe("api")
        for step in API_STEPS:
            self.assertIn(
                f"[r3probe] {step} ok".encode(),
                out,
                f"step {step} did not pass\n{out.decode('utf-8', 'replace')}",
            )
        self.assertIn(b"[r3probe] api done", out)
        self.assertEqual(status, 0)

    def test_c_mapped_memory_is_freed_at_exit(self):
        """vm_map pages, the image's frames and the stack's are the
        process's: its exit gives them back."""
        before = self._free_bytes()
        for run in range(MEM_RUNS):
            out, status = self._probe("mem")
            self.assertIn(b"[r3probe] mem touched", out, f"run {run}\n{out!r}")
            self.assertEqual(status, 0, f"run {run}")
        after = self._free_bytes()
        self.assertLessEqual(
            before - after,
            MEM_SLACK_BYTES,
            f"{MEM_RUNS} exited probes kept {(before - after) >> 10} KiB "
            f"(free {before >> 10} KiB before, {after >> 10} KiB after)",
        )

    def test_f_vector_state_survives_a_kernel_entry(self):
        """Regression: #796

        A kernel entry from ring 3 that returns to the interrupted code hands
        it back every vector register and the FP control registers as they
        were, although the kernel's C is free to use SSE: the first touch of a
        vm_map page, resolved by the #PF handler, and on x86_64 an int-0x80
        xfer_buffer_acquire, whose kernel C copies with SSE."""
        out, status = self._probe("fp")
        self.assertIn(b"[r3probe] fp ok", out, f"\n{out.decode('utf-8', 'replace')}")
        self.assertEqual(status, 0)

    def test_e_an_abi_refusal_ends_start_failed(self):
        """The start file ends an entry's -2 START_FAILED with
        WASMOS_ERR_DRIVER_ABI_MISMATCH; the supervisor reports both."""
        out, status = self._probe("abi-refuse")
        self.assertIn(b"[r3probe] abi-refuse", out, f"the probe did not run\n{out!r}")
        self.assertEqual(status, ABI_MISMATCH, f"exit status\n{out!r}")
        out = self._run(f"svc submit {ABI_UNIT} {PROBE} restart=never -- abi-refuse")
        self.assertIn(f"svc: {ABI_UNIT} accepted".encode(), out, f"submit\n{out!r}")
        match = None
        for _ in range(30):
            match = LAST_END.search(self._run(f"svc status {ABI_UNIT}"))
            if match:
                break
        self.assertIsNotNone(match, f"the unit never ended\n{self.session.tail()}")
        self.assertEqual(match.group(1), b"start failed")
        self.assertEqual(int(match.group(2)), ABI_MISMATCH)

    def _hold(self, probe: str, hold: "re.Pattern[bytes]") -> str:
        """Spawn `probe hold` and return the pid it reports."""
        start = self.session.send_command(f"spawn {probe} hold", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, hold, timeout_s=60),
            f"{probe} did not hold\n{self.session.tail()}",
        )
        self.assertTrue(self.session.expect_from(start, PROMPT, timeout_s=60))
        return hold.search(bytes(self.session.buf[start:])).group(1).decode()

    @requires_package("/examples/probes/r0probe.wap")
    def test_d_sysfs_reports_the_ring(self):
        """/sys/proc/<pid>/ring is 3 for the ring-3 probe and 0 for the probe
        the ring-0 loader runs."""
        pid = self._hold(PROBE, HOLD)
        self.assertEqual(self._value(f"/sys/proc/{pid}/ring"), b"3")
        r0 = self._hold(R0_PROBE, R0_HOLD)
        self.assertEqual(self._value(f"/sys/proc/{r0}/ring"), b"0")


if __name__ == "__main__":
    unittest.main()
