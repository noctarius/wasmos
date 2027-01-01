"""Installing packages into /user/apps through the app registry, and removing them.

`pkg install <path>` asks the registry (src/services/appreg;
docs/architecture/23-cli-and-user-space.md, "App Registry") to copy the package
into /user/apps under its file name; the registry verifies the copy and renames
it into place, and answers once a pass lists it. `pkg remove <file>` unlinks a
package file there. Both need apps.install, which the console shell holds and
which follows the requester to `pkg`; pkg_noinstall is the same utility without
it, and the registry refuses its requests.

The fixtures (examples/c/BUILD.py _registry_fixtures, _trust_fixtures):
- launch_probe.wap, signed with the build's app key: a publisher's;
- reg_unsigned.wap, unsigned, whose launcher claims "Media Player";
- reg_altered.wap, signed and then altered by one byte: no trusted key verifies
  it, so the registry refuses to install it.

The test boots its own system volume without an allowlist
(QemuConfig.volume_prepare), so reg_altered is not allowed, and its own copy of the /user image with the snapshot off: what it
installs has to reach the image to be there after the restart the last test
makes, and must not reach the build's image, which every other test boots.
"""

import os
import re
import shutil
import sys
import tempfile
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
    default_config,
    requires_package,
    skip_unless_built,
)

PROMPT = b"wamos> "
LINE = re.compile(
    rb"^(\w+)\t([^\t\r\n]*)\t([^\t\r\n]*)\t(/[^\t\r\n]*)((?:\t\w+)*)\r?$", re.M
)
INSTALLED = re.compile(rb"installed (/\S+) \((\w+), generation (\d+)\)")
REMOVED = re.compile(rb"removed (/\S+) \(generation (\d+)\)")


def _without_allow_list(tree: str) -> None:
    allow = os.path.join(tree, "system", "keys", "allow.lst")
    if os.path.exists(allow):
        os.remove(allow)


@requires_package(
    "system/services/appreg.wap",
    "system/utils/pkg.wap",
    "/examples/probes/pkg_noinstall.wap",
    "/examples/apps/launch_probe.wap",
    "/examples/apps/reg_unsigned.wap",
    "/examples/apps/reg_altered.wap",
)
class PkgInstallTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.root = tempfile.mkdtemp(prefix="wasmos-pkg-")
        source = default_config().userfs_image
        skip_unless_built(source, reason="no /user image to copy")
        cls.user = os.path.join(cls.root, "user.img")
        shutil.copyfile(source, cls.user)
        cls.session = cls.boot()

    @classmethod
    def boot(cls) -> QemuSession:
        cfg = replace(default_config(), volume_prepare=_without_allow_list)
        # Assignment rather than replace(): replace() re-runs __post_init__,
        # which refills userfs_image from the environment.
        cfg.userfs_image = cls.user
        cfg.userfs_snapshot = False
        session = QemuSession(cfg, timeout_s=200, echo=True)
        session.start()
        session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        session.require_examples_listed()
        return session

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()
        shutil.rmtree(cls.root, ignore_errors=True)

    def command(self, line: str) -> bytes:
        """Run `line` at the shell and return what it printed, up to the next
        prompt."""
        start = self.session.send_command(line, timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=90):
            self.fail(f"`{line}` did not finish\n--- tail ---\n{self.session.tail()}")
        out = bytes(self.session.buf)[start:]
        return out[: out.find(PROMPT)]

    def listing(self) -> dict:
        """`pkg list` as {path: [(trust, category, name, notes)]}."""
        out = self.command("pkg list")
        entries = {}
        for m in LINE.finditer(out):
            notes = tuple(n.decode() for n in m.group(5).split(b"\t") if n)
            entries.setdefault(m.group(4).decode(), []).append(
                (m.group(1).decode(), m.group(2).decode(), m.group(3).decode(), notes)
            )
        self.assertTrue(entries, f"`pkg list` listed nothing:\n{out!r}")
        return entries

    def install(self, path: str) -> re.Match:
        out = self.command(f"pkg install {path}")
        m = INSTALLED.search(out)
        self.assertIsNotNone(m, f"`pkg install {path}` did not install:\n{out!r}")
        return m

    def test_1_an_unsigned_package_installs_under_its_file_name(self):
        m = self.install("/examples/apps/reg_unsigned.wap")
        self.assertEqual(m.group(1), b"/user/apps/reg_unsigned.wap")
        self.assertEqual(m.group(2), b"unsigned")
        entries = self.listing()
        # The answer's generation is that of a listing which holds the package.
        self.assertEqual(
            entries.get("/user/apps/reg_unsigned.wap"),
            [("unsigned", "Tests", "reg_unsigned", ("renamed", "withheld"))],
            entries,
        )

    def test_2_a_signed_package_keeps_its_trust(self):
        m = self.install("/examples/apps/launch_probe.wap")
        self.assertEqual(m.group(2), b"publisher")
        entries = self.listing()
        self.assertEqual(
            entries.get("/user/apps/launch_probe.wap"),
            [("publisher", "Tests", "Launch Probe", ("icon",))],
            entries,
        )

    def test_3_an_altered_package_is_not_installed(self):
        out = self.command("pkg install /examples/apps/reg_altered.wap")
        self.assertIn(b"install failed", out, out)
        self.assertIn(b"ALTERED", out, out)
        self.assertNotIn("/user/apps/reg_altered.wap", self.listing())
        # The copy it verified is gone with it.
        listed = self.command("ls /user/apps")
        self.assertNotIn(b"reg_altered", listed, listed)
        self.assertNotIn(b".part", listed, listed)

    def test_4_without_apps_install_nothing_changes(self):
        out = self.command("pkg_noinstall install /examples/apps/reg_altered.wap")
        self.assertIn(b"NOT_AUTHORIZED", out, out)
        out = self.command("pkg_noinstall remove launch_probe")
        self.assertIn(b"NOT_AUTHORIZED", out, out)
        self.assertIn("/user/apps/launch_probe.wap", self.listing())

    def test_5_a_removed_package_is_no_longer_listed(self):
        out = self.command("pkg remove launch_probe")
        m = REMOVED.search(out)
        self.assertIsNotNone(m, out)
        self.assertEqual(m.group(1), b"/user/apps/launch_probe.wap")
        self.assertNotIn("/user/apps/launch_probe.wap", self.listing())
        out = self.command("pkg remove launch_probe.wap")
        self.assertIn(b"NOT_INSTALLED", out, out)

    def test_6_an_installed_package_is_there_after_a_restart(self):
        cls = type(self)
        cls.session.send("halt")
        self.assertTrue(
            cls.session.wait_for_exit(60),
            f"halt did not power off QEMU\n--- tail ---\n{cls.session.tail(4096)}",
        )
        cls.session.close()
        cls.session = None
        cls.session = cls.boot()
        entries = self.listing()
        self.assertEqual(
            entries.get("/user/apps/reg_unsigned.wap"),
            [("unsigned", "Tests", "reg_unsigned", ("renamed", "withheld"))],
            entries,
        )
        self.assertNotIn("/user/apps/launch_probe.wap", entries)


if __name__ == "__main__":
    unittest.main()
