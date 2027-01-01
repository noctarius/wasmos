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
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

PROBE_LINE = b"Tests\tLaunch Probe\t/examples/apps/launch_probe.wap"
PROMPT = b"wamos> "
REGISTRY_LISTING = re.compile(
    rb"\[workbench\] applications: \d+ \(registry generation \d+\)"
)
FALLBACK_SCAN_DONE = re.compile(rb"\[workbench\] applications: \d+ \(status 0\)")
# The least a launch after the registry's listing may add to an idle launch
# (test_z_a_launch_does_not_wait_behind_a_scan_the_registry_made_redundant).
SCAN_SLACK_S = 2.0


@requires_package("system/services/workbench.wap")
class WorkbenchAppsTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=200, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed(workbench=True)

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

    @requires_package("/examples/apps/launch_probe.wap")
    def test_listed_only_with_a_launcher(self):
        out = self.run_apps("")
        self.assertIn(PROBE_LINE, out, f"launch_probe is not listed:\n{out!r}")
        self.assertNotIn(
            b"hello_c.wap", out, "a package without an app manifest is listed"
        )

    @requires_package("/examples/apps/launch_probe.wap")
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

    def run_svc(self, args: str, expect: bytes) -> None:
        start = self.session.send_command(f"svc {args}", timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=60):
            self.fail(
                f"`svc {args}` did not finish\n--- tail ---\n{self.session.tail()}"
            )
        out = bytes(self.session.buf)[start:]
        self.assertIn(expect, out[: out.find(PROMPT)], f"`svc {args}`: {out!r}")

    def wait_for(self, mark: int, needle, what: str) -> None:
        if not self.session.expect_from(mark, needle, timeout_s=120):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}")

    def timed_launch(self) -> float:
        t0 = time.monotonic()
        out = self.run_apps("run Launch Probe")
        self.assertRegex(out, rb"started Launch Probe \(pid \d+\)", f"output: {out!r}")
        return time.monotonic() - t0

    @requires_package("/examples/apps/launch_probe.wap", "system/services/appreg.wap")
    def test_z_a_launch_does_not_wait_behind_a_scan_the_registry_made_redundant(self):
        """Regression: #1192 -- the workbench's own scan of the search path is
        the fallback for a time without the app registry's listing. A launch
        asked for during a scan waits for the scan to end, and the fallback scan
        went on to its end after the listing had arrived: every launch asked for
        in between waited for the whole scan (~24 s on aarch64 TCG), though the
        listing already named the entry. The workbench starting before the
        registry had listed is one way into that state; the registry ending and
        coming back, as here, is another.

        Timed against this machine's own fallback scan: with the registry
        stopped the scan runs to its end, and half that duration, but never
        less than SCAN_SLACK_S, bounds what a launch asked for after the listing
        returns may add to an idle launch. The floor absorbs spawn jitter, the
        requests a dropped scan still finishes, and filesystem contention where
        the whole scan takes about a second (x86 KVM). An idle launch is the
        faster of one with the registry running since boot and one after it
        listed again: a fallback scan the listing leaves running delays the
        second as well."""
        idle_before_s = self.timed_launch()
        mark = self.session.mark()
        t0 = time.monotonic()
        self.run_svc("stop appreg", b"svc: stopping appreg")
        self.wait_for(mark, FALLBACK_SCAN_DONE, "the fallback scan never ended")
        scan_s = time.monotonic() - t0

        mark = self.session.mark()
        self.run_svc("start appreg", b"svc: starting appreg")
        self.wait_for(mark, REGISTRY_LISTING, "the registry never listed again")
        idle_s = min(idle_before_s, self.timed_launch())

        mark = self.session.mark()
        self.run_svc("stop appreg", b"svc: stopping appreg")
        self.wait_for(
            mark, b"[workbench] the app registry ended", "the workbench missed the end"
        )
        mark = self.session.mark()
        self.run_svc("start appreg", b"svc: starting appreg")
        self.wait_for(mark, REGISTRY_LISTING, "the registry never listed again")
        launch_s = self.timed_launch()
        self.assertLess(
            launch_s,
            idle_s + max(scan_s / 2, SCAN_SLACK_S),
            f"a launch after the listing took {launch_s:.2f} s; idle {idle_s:.2f} s, "
            f"the whole fallback scan {scan_s:.2f} s",
        )


if __name__ == "__main__":
    unittest.main()
