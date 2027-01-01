"""The app registry lists the build's packages from the signed app catalog, and
a launch of a package shown as verified is checked when it starts (#974).

The build ships /wasmos/system/apps.catalog (make_wasmos_app --catalog,
scripts/system/BUILD.py), signed with the system key: every package it installs
in the registry's search path with its trust and the prefix the registry lists
it from. Until the first refresh the registry lists those packages from the
catalog without opening or verifying them (docs/architecture/23-cli-and-user-
space.md, "App Registry"), so the trust it shows is advisory. A launch of a
package shown as SYSTEM or PUBLISHER carries SPAWN_WATCH_FLAG_VERIFIED, and the
process manager refuses it with proc_spawn.NOT_VERIFIED when the package no
longer verifies so (docs/architecture/09-process-and-ipc.md, "Watched Spawn");
the workbench then asks the registry afresh and puts the question to the user
with what it says now.

The test boots its own examples volume (QemuConfig.examples_prepare) in which
/examples/apps/launch_probe.wap (signed with the build's app key) has one byte
of its module changed after the build (scripts/tamper_byte.py), as a package
replaced on disk would be:

- the boot listing still shows it as a publisher's: the catalog's word;
- launch_request (examples/c/launch_request) asks the workbench to start it;
  the probe declares nothing beyond ipc.basic, so the workbench starts it at
  once, shown verified, and the process manager refuses it; the workbench
  asks the user again with the fresh trust, altered, and Esc cancels: nothing
  ran;
- `pkg refresh` reads every package, and the listing shows it as invalid.
"""

import os
import re
import subprocess
import sys
import unittest
from dataclasses import replace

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

PROMPT = b"wamos> "
PROBE = "/examples/apps/launch_probe.wap"
LINE = re.compile(
    rb"^(\w+)\t([^\t\r\n]*)\t([^\t\r\n]*)\t(/[^\t\r\n]*)((?:\t\w+)*)\r?$", re.M
)
# abi/errors.yaml workbench (36).CANCELLED (4), packed.
WORKBENCH_CANCELLED = -((36 << 16) | 4)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/apps.catalog",
    "system/services/appreg.wap",
    "system/services/workbench.wap",
    "system/utils/pkg.wap",
    "/examples/probes/launch_request.wap",
    "/examples/apps/launch_probe.wap",
)
class AppCatalogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def tamper_probe(tree):
            probe = os.path.join(tree, PROBE.removeprefix("/examples/"))
            subprocess.run(
                [
                    sys.executable,
                    os.path.join(SCRIPTS, "tamper_byte.py"),
                    probe,
                    probe + ".altered",
                ],
                check=True,
            )
            os.replace(probe + ".altered", probe)

        cfg = replace(default_config(), examples_prepare=tamper_probe)
        # The workbench's question is a window: the compositor needs a display.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed()
        await_desktop_apps(cls.session)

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

    def run_pkg(self, args: str) -> bytes:
        """What `pkg <args>` printed, up to the next prompt."""
        start = self.session.send_command(f"pkg {args}", timeout_s=60)
        self.expect(start, PROMPT, f"`pkg {args}` did not finish")
        out = bytes(self.session.buf)[start:]
        return out[: out.find(PROMPT)]

    def probe_trust(self) -> str:
        """The trust `pkg list` lists the altered probe with."""
        out = self.run_pkg("list")
        trusts = [
            m.group(1).decode()
            for m in LINE.finditer(out)
            if m.group(4) == PROBE.encode()
        ]
        self.assertEqual(len(trusts), 1, f"the probe listed as {trusts}:\n{out!r}")
        return trusts[0]

    def test_1_the_boot_listing_is_the_catalogs(self):
        self.assertTrue(
            self.session.expect_from(0, b"[appreg] app catalog: ", timeout_s=60),
            f"the registry did not take the catalog\n{self.session.tail()}",
        )
        self.assertEqual(self.probe_trust(), "publisher")

    def test_2_a_launch_shown_verified_asks_again(self):
        start = self.session.send_command(
            f"spawn /examples/probes/launch_request {PROBE}"
        )
        self.expect(
            start,
            f"[workbench] {PROBE} is not as listed: now invalid".encode(),
            "the refused launch was not described afresh",
        )
        self.expect(
            start,
            b"[workbench] asking again: launch_probe.wap changed since it was listed",
            "the user was not asked again",
        )
        self.expect(
            start,
            b"[workbench] launch_probe.wap is from (altered: the system will refuse it)",
            "the question does not show the fresh trust",
        )
        self.expect(start, b"[workbench] question armed", "the question never armed")
        self.session.monitor.hmp("sendkey esc")
        self.expect(
            start, b"[workbench] cancelled launch_probe.wap", "Esc did not cancel"
        )
        self.expect(
            start,
            f"[test] launch_request status={WORKBENCH_CANCELLED}".encode(),
            "the requester was not answered CANCELLED",
        )
        self.assertNotIn(
            b"[test] launch_probe argv=",
            bytes(self.session.buf[start:]),
            "the altered package ran",
        )

    def test_3_a_refresh_shows_the_real_trust(self):
        out = self.run_pkg("refresh")
        self.assertIn(b"generation", out, f"`pkg refresh` failed:\n{out!r}")
        self.assertEqual(self.probe_trust(), "invalid")


if __name__ == "__main__":
    unittest.main()
