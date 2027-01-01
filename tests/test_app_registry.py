"""The app registry: the installed applications and how far each is trusted.

The registry (src/services/appreg; docs/architecture/23-cli-and-user-space.md,
"App Registry") lists the packages with app launchers in APP_PATH and
/user/apps, and asks the process manager how far it trusts each
(PROC_IPC_APP_VERIFY). An unverified package whose launcher has the name of a
verified app's is listed under its file name instead, and without a
verified app's icon. `pkg list` prints the listing, one line per launcher:
"<trust>\t<category>\t<name>\t<path>[\t<note>]"; `pkg openers <file>` the apps
that open a file, "<role>\t<trust>\t<name>\t<path>[\t<note>]"; `pkg describe
<path>` one package file anywhere, listed or not, as a line like list's with an
empty category (APPREG_IPC_DESCRIBE_REQ: read and verified afresh, then held
to the naming rule against the listing); `pkg watch` waits for the listing to
change.

The fixtures (examples/c/launch_probe, examples/c/BUILD.py _registry_fixtures):
- launch_probe.wap, signed with the build's app key: a publisher's;
- the media player (src/utils/player), signed with the system key;
- reg_unsigned.wap, unsigned, whose launcher claims "Media Player" with the
  launch probe's icon, and which opens .mid files as the player does;
- reg_altered.wap, signed and then altered by one byte, with the launch
  probe's icon: invalid, until
  `trust allow` lets it start, and a refresh then lists it as allowed.

`trust allow` writes /wasmos/system/keys/allow.lst, so the test boots its own
system volume, without an allowlist, as tests/test_app_verify.py does.
"""

import os
import re
import sys
import unittest
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
LINE = re.compile(
    rb"^(\w+)\t([^\t\r\n]*)\t([^\t\r\n]*)\t(/[^\t\r\n]*)((?:\t\w+)*)\r?$", re.M
)
GENERATION = re.compile(rb"generation (\d+)")
OPENER = re.compile(
    rb"^(editor|viewer)\t(\w+)\t([^\t\r\n]*)\t(/[^\t\r\n]*)((?:\t\w+)*)\r?$", re.M
)
PKG = "/wasmos/system/utils/pkg"


@requires_package(
    "system/services/appreg.wap",
    "system/utils/pkg.wap",
    "system/utils/player.wap",
    "/examples/apps/launch_probe.wap",
    "/examples/apps/reg_unsigned.wap",
    "/examples/apps/reg_altered.wap",
)
class AppRegistryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def without_allow_list(tree):
            allow = os.path.join(tree, "system", "keys", "allow.lst")
            if os.path.exists(allow):
                os.remove(allow)

        cls.session = QemuSession(
            replace(default_config(), volume_prepare=without_allow_list),
            timeout_s=200,
            echo=True,
        )
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def run_pkg(self, args: str) -> bytes:
        """Run `pkg <args>` and return what it printed, up to the next prompt.
        `pkg` itself waits for the registry's first pass to end."""
        start = self.session.send_command(f"pkg {args}".strip(), timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=90):
            self.fail(
                f"`pkg {args}` did not finish\n--- tail ---\n{self.session.tail()}"
            )
        out = bytes(self.session.buf)[start:]
        return out[: out.find(PROMPT)]

    def listing(self) -> dict:
        """`pkg list` as {path: [(trust, category, name, notes)]}."""
        out = self.run_pkg("list")
        entries = {}
        for m in LINE.finditer(out):
            notes = tuple(n.decode() for n in m.group(5).split(b"\t") if n)
            entries.setdefault(m.group(4).decode(), []).append(
                (m.group(1).decode(), m.group(2).decode(), m.group(3).decode(), notes)
            )
        self.assertTrue(entries, f"`pkg list` listed nothing:\n{out!r}")
        return entries

    def openers(self, name: str) -> list:
        """`pkg openers <name>` as [(role, trust, name, path, notes)]."""
        out = self.run_pkg(f"openers {name}")
        self.assertNotIn(b"failed", out, out)
        return [
            (
                m.group(1).decode(),
                m.group(2).decode(),
                m.group(3).decode(),
                m.group(4).decode(),
                tuple(n.decode() for n in m.group(5).split(b"\t") if n),
            )
            for m in OPENER.finditer(out)
        ]

    def refresh(self) -> int:
        out = self.run_pkg("refresh")
        m = GENERATION.search(out)
        self.assertIsNotNone(m, f"`pkg refresh` gave no generation:\n{out!r}")
        return int(m.group(1))

    def test_each_package_is_listed_with_its_trust(self):
        entries = self.listing()
        probe = entries.get("/examples/apps/launch_probe.wap")
        self.assertEqual(
            probe, [("publisher", "Tests", "Launch Probe", ("icon",))], entries
        )
        player = entries.get("/wasmos/system/utils/player.wap")
        self.assertTrue(player, entries)
        self.assertEqual(
            [(e[0], e[2], e[3]) for e in player],
            [("system", "Media Player", ("icon",))],
        )
        self.assertNotIn(
            "/examples/hello/hello_c.wap", entries, "a package without launchers"
        )

    def test_an_unverified_package_never_takes_a_verified_app_s_name(self):
        entries = self.listing()
        self.assertEqual(
            entries.get("/examples/apps/reg_unsigned.wap"),
            [("unsigned", "Tests", "reg_unsigned", ("renamed", "withheld"))],
            "renamed, and without an icon",
        )
        named = [p for p, es in entries.items() for e in es if e[2] == "Media Player"]
        self.assertEqual(named, ["/wasmos/system/utils/player.wap"])

    def test_an_unverified_opener_never_takes_a_verified_app_s_name(self):
        self.assertEqual(
            self.openers("/user/tune.mid"),
            [
                (
                    "viewer",
                    "system",
                    "Media Player",
                    "/wasmos/system/utils/player.wap",
                    (),
                ),
                (
                    "viewer",
                    "unsigned",
                    "reg_unsigned",
                    "/examples/apps/reg_unsigned.wap",
                    ("renamed",),
                ),
            ],
        )
        self.assertEqual(
            self.openers("notes.lpd"),
            [
                (
                    "editor",
                    "publisher",
                    "Launch Probe",
                    "/examples/apps/launch_probe.wap",
                    (),
                )
            ],
        )
        self.assertEqual(self.openers("notes.zqx"), [], "nothing opens .zqx")

    def describe(self, path: str) -> tuple:
        """`pkg describe <path>` as (trust, name, notes)."""
        out = self.run_pkg(f"describe {path}")
        m = LINE.search(out)
        self.assertIsNotNone(m, f"`pkg describe {path}` described nothing:\n{out!r}")
        self.assertEqual(m.group(2), b"", out)
        self.assertEqual(m.group(4).decode(), path, out)
        notes = tuple(n.decode() for n in m.group(5).split(b"\t") if n)
        return (m.group(1).decode(), m.group(3).decode(), notes)

    def test_a_described_package_is_verified_and_named(self):
        # Before test_a_refresh_sees_a_trust_change, which allows reg_altered.
        self.assertEqual(
            self.describe("/examples/apps/launch_probe.wap"),
            ("publisher", "Launch Probe", ("icon",)),
        )
        self.assertEqual(
            self.describe("/examples/apps/reg_unsigned.wap"),
            ("unsigned", "reg_unsigned", ("renamed", "withheld")),
            "the naming rule holds for a described package",
        )
        self.assertEqual(
            self.describe("/examples/apps/reg_altered.wap"),
            ("invalid", "Registry Altered", ("withheld",)),
        )
        # Packages without launchers, which the listing does not hold.
        entries = self.listing()
        for path in ("/examples/hello/hello_c.wap", "/examples/probes/aotunsig.wap"):
            self.assertNotIn(path, entries)
        self.assertEqual(self.describe("/examples/hello/hello_c.wap")[0], "publisher")
        self.assertEqual(self.describe("/examples/probes/aotunsig.wap")[0], "unsigned")

    def test_a_describe_refuses_what_is_not_a_package(self):
        for path in ("/wasmos/system/sysinit.rc", "/wasmos/apps/no_such_package.wap"):
            out = self.run_pkg(f"describe {path}")
            self.assertIn(b"pkg: describe failed: appreg.NOT_A_PACKAGE", out, out)

    def test_a_refresh_sees_a_trust_change(self):
        entries = self.listing()
        self.assertEqual(
            entries.get("/examples/apps/reg_altered.wap"),
            [("invalid", "Tests", "Registry Altered", ("withheld",))],
            "a verified app's icon, under a name of its own",
        )
        unchanged = self.refresh()
        self.assertEqual(self.refresh(), unchanged, "a pass that changed nothing")
        start = self.session.send_command(
            "trust allow /examples/apps/reg_altered.wap", timeout_s=30
        )
        if not self.session.expect_from(start, b"may now start", timeout_s=30):
            self.fail(f"trust allow failed\n--- tail ---\n{self.session.tail()}")
        self.assertEqual(self.refresh(), unchanged + 1, "the change was not seen")
        self.assertEqual(
            self.listing().get("/examples/apps/reg_altered.wap"),
            [("allowed", "Tests", "Registry Altered", ("withheld",))],
        )

    def test_z_a_watcher_is_told_when_the_listing_changes(self):
        # Last (unittest runs the methods by name): it installs a package.
        watching = re.compile(rb"watching generation (\d+)")
        changed = re.compile(rb"changed generation (\d+)")
        start = self.session.send_command(f"spawn {PKG} watch", timeout_s=30)
        if not self.session.expect_from(start, watching, timeout_s=60):
            self.fail(f"`pkg watch` did not start\n--- tail ---\n{self.session.tail()}")
        before = int(watching.search(bytes(self.session.buf)[start:]).group(1))
        out = self.run_pkg("install /examples/apps/launch_probe.wap")
        self.assertIn(b"installed /user/apps/launch_probe.wap", out, out)
        if not self.session.expect_from(start, changed, timeout_s=60):
            self.fail(f"the watcher was not told\n--- tail ---\n{self.session.tail()}")
        after = int(changed.search(bytes(self.session.buf)[start:]).group(1))
        self.assertGreater(after, before)
        self.assertIn("/user/apps/launch_probe.wap", self.listing())


if __name__ == "__main__":
    unittest.main()
