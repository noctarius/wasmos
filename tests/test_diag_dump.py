"""A diagnosis request reports where every CPU is, including one with IRQs masked.

The harness asks a wedged guest for a diagnosis when a command stalls
(QemuSession.request_guest_diagnosis): on x86_64 with the monitor NMI, which
QEMU delivers to CPU 0 only; on aarch64, whose virt machine refuses the
monitor's NMI, by writing a byte to a second PL011 the kernel owns (the
diagnosis doorbell, debug.diag_doorbell). The CPU the request reaches asks
every other CPU for its own pc, sp, fp and frame-pointer backtrace -- a
running thread's stack can only be unwound by the CPU executing it -- and
prints every answer as one `[diag] cpu backtraces` block before the thread
table.

The CPU a hang investigation most needs is one that takes no ordinary
interrupt, so the boot option debug.diag_spin_test=1 makes CPU 1, once it has
answered a first diagnosis round, spin with interrupts masked until it answers
the next one. This boots with it, asks for a diagnosis, waits for CPU 1 to
report spinning, asks again, and checks that the second block names every
online CPU as answered (CPU 1 included), that the thread table follows, that
CPU 1 then resumes and the shell answers, and -- on aarch64 -- that the doorbell
UART stayed the kernel's: device-manager did not hand it to the user-space
serial driver.

Regression: #998 -- under HVF the aarch64 kernel read GICR_TYPER in 32-bit
halves, which read 0, so no secondary CPU started and a block asked one CPU.
"""

import os
import platform
import re
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_accel, default_config, guest_arch

NOT_RUN = re.compile(rb"\[diag-spin-test\] needs [^\r\n]*")
SPINNING = re.compile(rb"\[diag-spin-test\] cpu 1 spinning masked")
RESUMED = re.compile(
    rb"\[diag-spin-test\] cpu 1 answered round (\d+) while masked; resuming"
)
DOORBELL = re.compile(rb"\[diag\] doorbell pl011 mmio=0*9040000 intid=40 as (FIQ|IRQ)")
HEADER = re.compile(
    rb"\[diag\] cpu backtraces round=(\d+) receiver=(\d+) cpus=(\d+) answered=(\d+)\r?\n"
)
# CPU 1's answer line and its frames, up to the next CPU's line or the block's end.
CPU1_ANSWER = re.compile(
    rb"\[diag\] bt cpu=1 pid=\d+ tid=\d+ pc=[0-9a-f]{16} .*?"
    rb"(?=\[diag\] bt cpu=|\[diag\] cpu backtraces end|\Z)",
    re.S,
)
SPIN_SYMBOL = re.compile(
    rb"\((?:diag_spin_test_spin|kernel_boot_diag_spin_test_idle)\)"
)
# A frame of a backtrace, and the idle thread's loop that runs the spin: the
# walk from wherever in the spin CPU 1 was interrupted always reaches it.
FRAME = re.compile(rb"\[diag\] bt   \[\d+\] [0-9a-f]{16}")
PAST_SPIN = re.compile(rb"\[diag\] bt   \[\d+\] [0-9a-f]{16} \(idle_entry\)")
NO_ANSWER = re.compile(rb"\[diag\] bt cpu=(\d+) no answer")
DOORBELL_DRIVER = re.compile(rb"\[serial\] driver ready pl011 mmio=0x9040000")
KERNEL_OWNED = re.compile(
    rb"\[device-manager\] not driving the device of \S+: it belongs to the kernel"
)


TIMEOUT_SCALE = float(os.environ.get("WASMOS_TEST_TIMEOUT_SCALE", "1") or "1")


def _log(session: QemuSession) -> bytes:
    """The console and the kernel-log port together: kernel log lines may
    reach either or both."""
    return bytes(session.buf) + session.syslog_tail(1 << 20).encode()


def _nmi_held_back() -> bool:
    """Whether this is an x86_64 guest under TCG on an arm64 host, where QEMU
    keeps a CPU NMI-blocked past its handler (#796) and a monitor NMI is taken
    for a shootdown's signal counted ahead of it (#969)."""
    if guest_arch() != "x86_64":
        return False
    accel = os.environ.get("WASMOS_QEMU_ACCEL") or default_accel("x86_64")
    return accel == "tcg" and platform.machine().lower() in ("arm64", "aarch64")


def _await_log(session: QemuSession, pattern: re.Pattern, timeout_s: float) -> bool:
    """Waits until `pattern` occurs in the console or the kernel log, pumping
    the console meanwhile."""
    deadline = time.monotonic() + timeout_s * TIMEOUT_SCALE
    while not pattern.search(_log(session)):
        if time.monotonic() >= deadline:
            return False
        session.await_output(b"\x00never\x00", timeout_s=0.3)
    return True


class DiagDumpTest(unittest.TestCase):
    session: QemuSession | None = None
    skip_reason: str = ""
    mark: int = 0
    requested: bool = False

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.smp_count = max(cfg.smp_count, 2)
        cfg.kernel_options = ("debug.diag_spin_test=1",)
        cls.session = s = QemuSession(cfg, timeout_s=240, echo=False)
        s.start()
        try:
            s.require_prompt(timeout_s=200)
        except BaseException:
            s.close()
            cls.session = None
            raise
        if guest_arch() == "aarch64" and not s.has_diag_doorbell():
            cls.skip_reason = f"no diagnosis doorbell: {s.diag_doorbell_absent}"
            return
        log = _log(s)
        not_run = NOT_RUN.search(log)
        if not_run:
            cls.skip_reason = not_run.group(0).decode()
            return
        # The first request makes CPU 1 spin with IRQs masked; the second is
        # the one under test.
        first = len(s.buf)
        s.request_guest_diagnosis()
        if not s.expect_from(first, b"[diag] live=", timeout_s=30):
            if _nmi_held_back():
                cls.skip_reason = (
                    "x86_64 under TCG on an arm64 host: QEMU holds NMIs back (#796) and "
                    "the shootdown's signal count takes the monitor NMI (#969)"
                )
            return
        if _await_log(s, SPINNING, 30):
            cls.mark = len(s.buf)
            s.request_guest_diagnosis()
            cls.requested = True
        elif _nmi_held_back() and 1 in {
            int(c) for c in NO_ANSWER.findall(bytes(s.buf[first:]))
        }:
            # CPU 1 starts spinning only after it answered the first round; the
            # first dump says it did not, because its diagnosis NMI was held.
            cls.skip_reason = (
                "x86_64 under TCG on an arm64 host: QEMU held CPU 1's diagnosis NMI "
                "back (#796), so it never answered the first round and never spun"
            )

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_every_cpu_answers_and_the_machine_runs_on(self) -> None:
        s = self.session
        assert s is not None
        if self.skip_reason:
            self.skipTest(self.skip_reason)
        log = _log(s)
        if guest_arch() == "aarch64":
            doorbell = DOORBELL.search(log)
            self.assertIsNotNone(
                doorbell,
                "the kernel did not take the doorbell UART named by debug.diag_doorbell",
            )
            if doorbell.group(1) != b"FIQ":
                self.skipTest(
                    "the kernel does not own Group 0 on this GIC (#382): a CPU with "
                    "IRQs masked cannot answer"
                )
        self.assertTrue(
            self.requested,
            "no first dump, or CPU 1 never reported spinning with interrupts masked "
            "after it; the test proves nothing",
        )
        self.assertTrue(
            s.expect_from(self.mark, b"[diag] live=", timeout_s=30),
            f"the guest printed no thread table after the second diagnosis request.\n"
            f"--- tail ---\n{s.tail(4096)}\n",
        )
        # The kernel writes the block straight to the console UART, which the
        # user-space vt shares; the vt may print over it, and republish the
        # kernel-log copy of it afterwards, so a copy can be garbled or appear
        # twice. Every copy belongs to the one round this request opened.
        s.expect_from(self.mark, SPIN_SYMBOL, timeout_s=15)
        dump = bytes(s.buf[self.mark :])
        rounds = {h[0] for h in HEADER.findall(dump)}
        self.assertEqual(
            len(rounds),
            1,
            f"expected the per-CPU block of one round, found rounds {sorted(rounds)}.\n"
            f"--- dump ---\n{dump.decode('utf-8', 'replace')[:8000]}\n",
        )
        header = HEADER.search(dump)
        _round, _receiver, cpus, answered = header.groups()
        self.assertEqual(
            int(cpus),
            s.cfg.smp_count,
            "the block does not ask every CPU: one never came online (#998 under HVF)",
        )
        missing = sorted({int(c) for c in NO_ANSWER.findall(dump)})
        self.assertEqual(
            missing,
            [],
            f"CPUs {missing} did not answer (CPU 1 spins with IRQs masked).\n"
            f"--- dump ---\n{dump.decode('utf-8', 'replace')[:8000]}\n",
        )
        self.assertEqual(int(answered), s.cfg.smp_count)
        answers = [m.group(0) for m in CPU1_ANSWER.finditer(dump)]
        self.assertTrue(
            any(SPIN_SYMBOL.search(a) for a in answers),
            f"CPU 1's answer does not show it inside the masked spin.\n--- dump ---\n"
            f"{dump.decode('utf-8', 'replace')[:8000]}\n",
        )
        # Its own frame-pointer walk, not only the interrupted pc: a walk that
        # fails leaves the pc line alone.
        self.assertTrue(
            any(FRAME.search(a) for a in answers),
            f"CPU 1's answer carries no backtrace frame.\n--- dump ---\n"
            f"{dump.decode('utf-8', 'replace')[:8000]}\n",
        )
        self.assertTrue(
            any(PAST_SPIN.search(a) for a in answers),
            f"CPU 1's backtrace does not reach the idle loop that runs the spin.\n"
            f"--- dump ---\n{dump.decode('utf-8', 'replace')[:8000]}\n",
        )
        self.assertLess(
            header.start(),
            dump.find(b"[diag] thread table"),
            "the thread table does not follow the per-CPU block",
        )
        # The dump returned: CPU 1 saw its answer recorded and went back to
        # scheduling, and the shell answers.
        start = s.send_command("echo diag-alive", timeout_s=30)
        self.assertTrue(
            s.expect_from(start, b"diag-alive", timeout_s=30),
            "the shell did not answer after the diagnosis dump",
        )
        self.assertTrue(
            _await_log(s, RESUMED, 15),
            "CPU 1 never resumed after the dump captured it",
        )

    def test_the_doorbell_uart_is_not_given_to_a_driver(self) -> None:
        if guest_arch() != "aarch64":
            self.skipTest("the doorbell UART is aarch64's")
        assert self.session is not None
        if not self.session.has_diag_doorbell():
            self.skipTest(f"no diagnosis doorbell: {self.session.diag_doorbell_absent}")
        log = _log(self.session)
        self.assertIsNone(
            DOORBELL_DRIVER.search(log),
            "the user-space serial driver bound the kernel's doorbell UART",
        )
        self.assertIsNotNone(
            KERNEL_OWNED.search(log),
            "device-manager did not report the doorbell UART as the kernel's",
        )


if __name__ == "__main__":
    unittest.main()
