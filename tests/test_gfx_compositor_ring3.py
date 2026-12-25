"""gfx-compositor runs in ring 3 / EL0 (#175 P3; docs/architecture/11-ring3-
isolation-and-separation.md, "Native Service Isolation").

gfx-compositor is a native `.wap` built for the ring-3 loader
(src/services/gfx_compositor/BUILD.py, native(ring3=True)). The process the
"gfx" service name resolves to reports ring 3 in /sys/proc/<pid>/ring. What it
composites is checked by the graphics-and-input and desktop-and-vt batteries,
which run against this build: test_native_borrow_revoke.py,
test_gfx_surface_recycle.py, test_gfx_keyboard.py and
test_vt_framebuffer_ownership.py among others.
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

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "


@requires_package("system/services/gfxcomp.wap")
class GfxCompositorRing3Test(unittest.TestCase):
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

    def test_gfx_compositor_runs_in_ring3(self):
        """/sys/proc/<pid>/ring reads 3 for the process serving "gfx"."""
        pid = self._value("/sys/services/gfx/pid").decode()
        self.assertRegex(pid, r"^\d+$", "the gfx service is not registered")
        self.assertEqual(self._value(f"/sys/proc/{pid}/ring"), b"3")


if __name__ == "__main__":
    unittest.main()
