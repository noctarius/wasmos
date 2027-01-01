"""net-stack runs in ring 3 / EL0 (#175 P4; docs/architecture/11-ring3-
isolation-and-separation.md, "Native Service Isolation").

net-stack is a native `.wap` built for the ring-3 loader
(src/services/net_stack/BUILD.py, native(ring3=True)). The process the
"net.stack" service name resolves to reports ring 3 in /sys/proc/<pid>/ring.
What it serves is checked by the networking tests, which run against this
build: test_virtio_net_e2e.py, test_net_stack_tcp_echo_e2e.py,
test_net_stack_udp_echo_e2e.py, test_net_stack_tcp_server_e2e.py and the TLS
tests among others.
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
ETH0_READY = re.compile(rb"\[net-stack\] eth0 \d+\.\d+\.\d+\.\d+/\d+ ready")


@requires_package("system/services/net_stack.wap")
class NetStackRing3Test(unittest.TestCase):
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

    def test_net_stack_runs_in_ring3(self):
        """/sys/proc/<pid>/ring reads 3 for the process serving "net.stack",
        once it has brought eth0 up over DHCP."""
        self.assertTrue(
            self.session.expect(ETH0_READY, timeout_s=90),
            f"net-stack did not bring eth0 up\n{self.session.tail()}",
        )
        pid = self._value("/sys/services/net.stack/pid").decode()
        self.assertRegex(pid, r"^\d+$", "the net.stack service is not registered")
        self.assertEqual(self._value(f"/sys/proc/{pid}/ring"), b"3")


if __name__ == "__main__":
    unittest.main()
