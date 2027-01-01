"""The workbench opens a document with the app whose manifest claims its
extension (#527).

/examples/apps/launch_probe (examples/c/launch_probe) claims `.lpd` as its editor
document type ([[app.document]]); /examples/probes/open_probe
(examples/c/open_probe) asks the workbench which apps open a path
(WORKBENCH_IPC_OPENERS_REQ), prints the answer, and starts the first on the
document (WORKBENCH_IPC_LAUNCH_REQ by path, the document its one argument).
launch_probe prints the argument it was given. A path whose extension nothing
claims has no openers.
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

from qemu_test_framework import (
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

# The workbench's catalog is the app registry's, which answers OPENERS.
SCANNED = re.compile(rb"\[workbench\] applications: \d+ \(registry generation \d+\)")


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/services/workbench.wap",
    "system/services/appreg.wap",
    "system/utils/svc.wap",
    "/examples/probes/open_probe.wap",
    "/examples/apps/launch_probe.wap",
)
class WorkbenchOpenTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # The workbench needs the compositor to own a framebuffer: -nographic
        # would remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed(workbench=True)
        await_desktop_apps(cls.session)
        # OPENERS answers NOT_READY until the registry's first pass has ended.
        if not cls.session.expect_from(0, SCANNED, timeout_s=120):
            raise RuntimeError(f"the workbench never scanned\n{cls.session.tail()}")

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what):
        if not self.session.expect_from(start, needle, timeout_s=60):
            self.fail(
                f"{what}: {needle!r} never arrived\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_a_claimed_document_opens_in_its_app(self):
        start = self.session.send_command(
            "spawn /examples/probes/open_probe openers /user/notes.lpd"
        )
        self.expect(
            start,
            b"[test] open_probe opener editor Launch Probe /examples/apps/launch_probe.wap",
            "launch_probe is not listed as the document's editor",
        )
        self.expect(start, b"[test] open_probe openers=1", "not exactly one opener")
        self.expect(start, b"[test] open_probe pid=", "the opener was not started")
        self.expect(
            start,
            b"[test] launch_probe argv=[/user/notes.lpd]",
            "launch_probe was not given the document",
        )

    def test_an_unclaimed_document_has_no_opener(self):
        start = self.session.send_command(
            "spawn /examples/probes/open_probe openers /user/notes.zqx"
        )
        self.expect(start, b"[test] open_probe openers=0", "a .zqx file has an opener")
        self.expect(start, b"[test] open_probe status=none", "something was started")

    def test_z_the_workbench_follows_a_restarted_registry(self):
        """The workbench hears of the registry's end, and follows the instance
        its supervisor starts next: a new listing comes, which takes a new WATCH
        and a buffer lent to the new instance, even when it is bound to the
        endpoint id of the one before."""
        start = self.session.send_command("svc kill appreg", timeout_s=20)
        self.expect(
            start, b"[workbench] the app registry ended", "the end went unheard"
        )
        relisted = re.compile(
            rb"\[workbench\] applications: \d+ \(registry generation \d+\)"
        )
        self.expect(start, relisted, "no listing of the restarted registry")
        # A document still opens in its app through the restarted registry.
        start = self.session.send_command(
            "spawn /examples/probes/open_probe openers /user/notes.lpd"
        )
        self.expect(start, b"[test] open_probe openers=1", "not exactly one opener")
        self.expect(start, b"[test] open_probe pid=", "the opener was not started")


if __name__ == "__main__":
    unittest.main()
