"""The workbench's Applications menu: which packages it lists, and starting one.

The workbench scans APP_PATH (scripts/system/sysinit.rc) for packages whose
app manifest has launchers and lists one menu entry per launcher
(docs/architecture/20-graphics-framebuffer-and-compositor.md, "Workbench").
CI has no pointer to open the menu with, so these cases go through the
workbench's own service, which serves the same catalog and starts an entry the
way selecting it does: the `apps` utility lists the catalog
(WORKBENCH_IPC_LIST_REQ) and starts an entry by name (WORKBENCH_IPC_LAUNCH_REQ).

The fixtures: launch_probe (examples/c/launch_probe) has an [app] table with
one launcher whose arguments it prints when it runs; hello_c, in the same
directory, has none and must not be listed.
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

PROBE_LINE = b"Tests\tLaunch Probe\t/boot/examples/launch_probe.wap"
PROMPT = b"wamos> "


@requires_package("system/services/workbench.wap")
class WorkbenchAppsTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=200, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def run_apps(self, args: str) -> bytes:
        """Run `apps <args>` and return what it printed, up to the next prompt.
        `apps` itself waits for the workbench to finish its first scan."""
        start = self.session.send_command(f"apps {args}".strip(), timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=60):
            self.fail(
                f"`apps {args}` did not finish\n--- tail ---\n{self.session.tail()}"
            )
        out = bytes(self.session.buf)[start:]
        return out[: out.find(PROMPT)]

    @requires_package("examples/launch_probe.wap")
    def test_listed_only_with_a_launcher(self):
        out = self.run_apps("")
        self.assertIn(PROBE_LINE, out, f"launch_probe is not listed:\n{out!r}")
        self.assertNotIn(
            b"hello_c.wap", out, "a package without an app manifest is listed"
        )

    @requires_package("examples/launch_probe.wap")
    def test_an_entry_starts_with_its_launcher_arguments(self):
        mark = self.session.mark()
        out = self.run_apps("run Launch Probe")
        self.assertRegex(out, rb"started Launch Probe \(pid \d+\)", f"output: {out!r}")
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] launch_probe argv=[--from][the catalog]", timeout_s=30
            ),
            f"launch_probe never ran\n--- tail ---\n{self.session.tail()}",
        )

    @requires_package("system/utils/terminal.wap")
    def test_the_terminal_starts_with_the_shell_it_needs(self):
        """Regression: #551 -- the terminal holds the shell's capabilities
        (svc.control among them) so it can start the shell, and a process may
        only start a package with capabilities it holds itself. The workbench
        held none of them, so every start of the terminal from the menu was
        refused by the process manager, while the menu reported a pid."""
        mark = self.session.mark()
        out = self.run_apps("run Terminal")
        self.assertRegex(out, rb"started Terminal \(pid \d+\)", f"output: {out!r}")
        self.assertTrue(
            self.session.expect_from(
                mark,
                re.compile(rb"\[terminal\] session on slot \d+, shell pid \d+"),
                timeout_s=60,
            ),
            f"the terminal never started its shell\n--- tail ---\n{self.session.tail()}",
        )

    def test_an_unknown_name_is_refused(self):
        out = self.run_apps("run No Such App")
        self.assertIn(b"cannot start No Such App: workbench.UNKNOWN_APP", out)


if __name__ == "__main__":
    unittest.main()
