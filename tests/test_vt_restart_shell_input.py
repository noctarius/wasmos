"""A restarted vt and console shell keep the console's input.

When the vt is killed, the supervisor restarts it; the console shell ends on
the vt's hangup and the supervisor restarts it too, on the same backoff. The new
shell registers with the new vt as its tty's writer, which is what routes the
console's input to it. Service names are never removed, so until the new vt
registers "vt" the name still resolves to the killed vt's dead endpoint. The
boot option debug.vt_register_delay_ms holds the vt's registration, so the
restarted shell always looks the name up while it is stale -- the window CI's
scheduling hit only some of the time. Each round kills the vt, requires the vt
to have held its registration and the shell to have met the dead endpoint, and
requires a typed command to be answered.

Regression: #486 -- the restarted shell's writer registration with the
restarting vt failed ("[cli] vt writer register failed; serial fallback"); the
shell printed its prompt but never received input again until reboot.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

ROUNDS = 3
REGISTER_DELAY_MS = 2000
REGISTER_FAILED = "[cli] vt writer register failed"
VT_DELAYED = "[vt] debug: registration delayed"
SHELL_MET_STALE = b"was gone; registered with its successor"


class VtRestartShellInputTest(unittest.TestCase):
    """Every vt restart leaves a console shell that answers what is typed."""

    session: QemuSession | None = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.kernel_options = (f"debug.vt_register_delay_ms={REGISTER_DELAY_MS}",)
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.force_stop()
            cls.session.close()
            cls.session = None

    def test_each_restarted_shell_receives_input(self) -> None:
        s = self.session
        assert s is not None
        for n in range(1, ROUNDS + 1):
            mark = s.send_command("svc kill vt", timeout_s=20)
            log = s.syslog_wait_count("[supervisor] cli@tty1 ended", n, 30)
            self.assertTrue(
                log,
                f"round {n}: the console shell did not end with its vt.\n"
                f"--- syslog ---\n{s.syslog_tail(4096)}\n",
            )
            # The boot is one delayed registration, so round n's is the
            # (n+1)-th.
            self.assertTrue(
                s.syslog_wait_count(VT_DELAYED, n + 1, 30),
                f"round {n}: the restarted vt did not hold its registration, so the "
                f"stale window was not exercised.\n--- syslog tail ---\n{s.syslog_tail(4096)}\n",
            )
            # The restarted shell reports the dead endpoint on its own slot,
            # which reaches serial once it is registered with the live vt; its
            # prompt follows, so the old shell's prompt cannot satisfy this.
            self.assertTrue(
                s.expect_from(mark, SHELL_MET_STALE, timeout_s=60),
                f"round {n}: the restarted shell never met the dead vt endpoint, so the "
                f"stale window was not exercised.\n--- tail ---\n{s.tail()}\n",
            )
            met = bytes(s.buf).find(SHELL_MET_STALE, mark)
            self.assertTrue(
                s.expect_from(met, b"wamos> ", timeout_s=30),
                f"round {n}: no prompt from the restarted shell.\n--- tail ---\n{s.tail()}\n",
            )
            word = f"vt-round-{n}-back"
            start = s.send_command(f"echo {word}", timeout_s=20)
            self.assertTrue(
                s.expect_from(start, word.encode(), timeout_s=30),
                f"round {n}: the restarted shell did not answer.\n"
                f"--- syslog tail ---\n{s.syslog_tail(4096)}\n--- tail ---\n{s.tail()}\n",
            )
        self.assertNotIn(
            REGISTER_FAILED,
            s.syslog_tail(1 << 20) + bytes(s.buf).decode("utf-8", errors="replace"),
            "a restarted shell fell back to serial output: its vt writer registration failed",
        )


if __name__ == "__main__":
    unittest.main()
