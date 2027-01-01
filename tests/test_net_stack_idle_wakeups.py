"""An idle net-stack sleeps until its next timer (docs/architecture/22-
networking-virtio-net-and-stack.md, "Stack Service Main Loop Structure").

Once eth0 is up, the CA store loaded and the entropy pool seeded, and nothing
uses the network, net-stack has nothing to do but run lwIP's timers -- the
DHCP fine timer every 500 ms and the ARP, DNS and reassembly timers every
second -- so it wakes a few times a second. It must not wake on a fixed
cadence of its own: every wake of a ring-3 service costs system calls.

/sys/proc/<pid>/dispatches counts how often the scheduler put the process on
a CPU; read twice, it counts the wakes in between. The test reads it across a
quiet window and bounds the rate.

Regression: #1327 -- net-stack capped its idle wait at 12 ms and sent an empty
NETDRV_IPC_RX_POLL on that cadence, ~160 wakes a second on an idle machine.
"""

import os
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

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
ETH0_READY = re.compile(rb"\[net-stack\] eth0 \d+\.\d+\.\d+\.\d+/\d+ ready")
# The last of net-stack's bring-up: after these nothing but lwIP's timers is
# pending (doc 22, "Stack Service Main Loop Structure").
CA_LOADED = b"[net-stack] tls: CA trust store loaded"
ENTROPY_SEEDED = b"[net-stack] tls: entropy seeded"
# The quiet window the rate is taken over, in seconds of host time.
WINDOW_S = 10.0
# An idle net-stack wakes ~10 times a second for lwIP's timers (10.1/s on
# aarch64 HVF). The bound is twice that, room for a wake by an unrelated
# message or a timer that fires late under load, and far below the ~168 a
# second of a fixed 12 ms cadence.
MAX_WAKES_PER_S = 20.0


@requires_package("system/services/net_stack.wap")
class NetStackIdleWakeupsTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def _stop_session(cls):
        try:
            cls.session.send("halt")
        except RuntimeError:
            pass
        cls.session.close()

    def _value(self, path: str) -> bytes:
        """What `cat path` printed, without the log lines sharing the console."""
        start = self.session.send_command(f"cat {path}", timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=60):
            self.fail(f"no prompt after 'cat {path}'\n{self.session.tail()}")
        out = bytes(self.session.buf[start:])
        out = out[: out.index(PROMPT)]
        out = out[: out.rfind(b"\n") + 1].replace(b"\r\n", b"\n")
        lines = [ln for ln in out.split(b"\n") if ln and not ln.startswith(b"[")]
        return lines[-1].strip() if lines else b""

    def _dispatches(self, pid: str) -> tuple[int, float]:
        value = self._value(f"/sys/proc/{pid}/dispatches")
        self.assertRegex(value, rb"^\d+$", f"/sys/proc/{pid}/dispatches read {value!r}")
        return int(value), time.monotonic()

    def test_idle_net_stack_wakes_only_for_its_timers(self):
        """An idle net-stack wakes at most MAX_WAKES_PER_S times a second."""
        self.assertTrue(
            self.session.expect(ETH0_READY, timeout_s=90),
            f"net-stack did not bring eth0 up\n{self.session.tail()}",
        )
        for line in (CA_LOADED, ENTROPY_SEEDED):
            self.assertTrue(
                self.session.expect(line, timeout_s=60),
                f"net-stack never logged {line!r}\n{self.session.tail()}",
            )
        pid = self._value("/sys/services/net.stack/pid").decode()
        self.assertRegex(pid, r"^\d+$", "the net.stack service is not registered")
        # Let the gratuitous ARP and the last replies of bring-up settle.
        time.sleep(2)
        first, t0 = self._dispatches(pid)
        time.sleep(WINDOW_S)
        second, t1 = self._dispatches(pid)
        rate = (second - first) / (t1 - t0)
        print(
            f"idle net-stack: {second - first} dispatches in {t1 - t0:.1f} s ({rate:.1f}/s)"
        )
        self.assertLessEqual(
            rate,
            MAX_WAKES_PER_S,
            f"an idle net-stack was dispatched {second - first} times in "
            f"{t1 - t0:.1f} s ({rate:.0f}/s)",
        )


if __name__ == "__main__":
    unittest.main()
