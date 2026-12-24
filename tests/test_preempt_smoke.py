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

from qemu_test_framework import QemuSession, default_config


class PreemptSmokeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            try:
                cls.session.send("halt")
            except Exception:
                pass
            cls.session.close()

    def test_preempt_marker(self):
        ok = self.session.expect(b"[test] preempt ok", timeout_s=20)
        if not ok:
            self.fail(
                f"Preempt marker not found.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_runtime_region_keeps_the_cpu_preemptible(self):
        """Regression: #803 -- entering a wasm runtime region (wasm3_runtime_enter)
        raised the CPU's preemption depth; a guest that blocked inside it left the
        level behind for every thread resumed on that CPU."""
        verdict = re.compile(
            rb"\[test\] runtime region preemptible (ok|failed[^\r\n]*)"
        )
        if not self.session.expect(verdict, timeout_s=20):
            self.fail(
                f"Runtime region marker not found.\n--- tail ---\n{self.session.tail()}\n"
            )
        line = verdict.search(self.session.buf).group(0).decode("utf-8", "replace")
        self.assertTrue(line.endswith(" ok"), line)


if __name__ == "__main__":
    unittest.main()
