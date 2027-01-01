"""How far the kernel trusts a package, asked ahead of a start (#530).

PROC_IPC_APP_VERIFY has the process manager read the package at a path, as a
path spawn reads it, and judge it with wasmos_app_trust, the signature check
every start of it makes. It answers with the trust level, the package's size
and the key id its signature names; nothing is started or logged. The app
registry asks it once per package to show the package as verified,
unverified or altered. /examples/probes/open_probe (examples/c/open_probe) asks it
for a path and prints the answer.

The fixtures are those of the signature policy (tests/test_signed_packages.py,
tests/test_trust.py): priv_probe is signed with the build's system key,
hello_c with its app key, priv_unsigned is not signed, priv_tampered is
priv_probe altered by one byte after signing, and hello_untrusted is hello_c
signed with a key the kernel does not trust until `trust allow` lets it start
anyway. The session runs on its own system volume without an allowlist
(QemuConfig.volume_prepare): `trust allow` writes /wasmos/system/keys/allow.lst,
and the build's tree is not to carry one that already allows hello_untrusted.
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

from qemu_test_framework import (
    QemuSession,
    default_config,
    examples_tree_dir,
    requires_package,
)

VERIFIED = re.compile(
    rb"\[test\] open_probe verify (\S+) status=(\S+) trust=(\S+) size=(\d+) key=([0-9a-f]{32})"
)
LISTED_KEY = re.compile(rb"key (?:Ed25519|RSA) ([0-9a-f]{32}) (\S+)")
NO_KEY = "0" * 32


@requires_package(
    "/examples/probes/open_probe.wap",
    "/examples/probes/priv_probe.wap",
    "/examples/probes/priv_unsigned.wap",
    "/examples/probes/priv_tampered.wap",
    "/examples/hello/hello_c.wap",
    "/examples/probes/hello_untrusted.wap",
)
class AppVerifyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def without_allow_list(tree):
            allow = os.path.join(tree, "system", "keys", "allow.lst")
            if os.path.exists(allow):
                os.remove(allow)

        cls.session = QemuSession(
            replace(default_config(), volume_prepare=without_allow_list),
            timeout_s=180,
            echo=True,
        )
        cls.session.start()
        cls.session.require_prompt()
        start = cls.session.send_command("trust list", timeout_s=30)
        cls.session.expect_from(start, b"system.pem", timeout_s=30)
        cls.session._pump(0.5)
        cls.keys = {
            f.decode(): i.decode()
            for i, f in LISTED_KEY.findall(bytes(cls.session.buf[start:]))
        }

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def verify(self, path):
        """Ask about `path`: (status, trust, size, key id)."""
        start = self.session.send_command(
            f"spawn /examples/probes/open_probe verify {path}"
        )
        needle = f"[test] open_probe verify {path} status=".encode()
        if not self.session.expect_from(start, needle, timeout_s=60):
            self.fail(f"no answer about {path}\n--- tail ---\n{self.session.tail()}\n")
        self.session.expect_from(start, b"key=", timeout_s=10)
        self.session._pump(0.25)
        for m in VERIFIED.finditer(bytes(self.session.buf[start:])):
            if m.group(1).decode() == path:
                return (
                    m.group(2).decode(),
                    m.group(3).decode(),
                    int(m.group(4)),
                    m.group(5).decode(),
                )
        tail = bytes(self.session.buf[start:]).decode(errors="replace")
        self.fail(f"the answer about {path} did not parse:\n{tail}")

    def staged_size(self, name, folder="probes"):
        return os.path.getsize(os.path.join(examples_tree_dir(), folder, name))

    def test_a_system_signed_package_is_system(self):
        self.assertIn("system.pem", self.keys, "trust list shows no system key")
        status, trust, size, key = self.verify("/examples/probes/priv_probe.wap")
        self.assertEqual((status, trust), ("none", "system"))
        self.assertEqual(size, self.staged_size("priv_probe.wap"))
        self.assertEqual(key, self.keys["system.pem"])

    def test_an_app_key_package_is_a_publishers(self):
        self.assertIn("apps.pem", self.keys, "trust list shows no app key")
        status, trust, size, key = self.verify("/examples/hello/hello_c.wap")
        self.assertEqual((status, trust), ("none", "publisher"))
        self.assertEqual(size, self.staged_size("hello_c.wap", "hello"))
        self.assertEqual(key, self.keys["apps.pem"])

    def test_an_unsigned_package_names_no_key(self):
        status, trust, size, key = self.verify("/examples/probes/priv_unsigned.wap")
        self.assertEqual((status, trust, key), ("none", "unsigned", NO_KEY))
        self.assertEqual(size, self.staged_size("priv_unsigned.wap"))

    def test_an_altered_package_is_invalid_and_nothing_is_logged(self):
        status, trust, _size, key = self.verify("/examples/probes/priv_tampered.wap")
        # The signature still names the system key; it no longer verifies.
        self.assertEqual((status, trust), ("none", "invalid"))
        self.assertEqual(key, self.keys["system.pem"])
        # Asking is not starting: the refusal a start logs is not made. The
        # kernel log is read once a later answer has arrived, so a refusal
        # logged by the first request would be there by then.
        self.verify("/examples/probes/priv_unsigned.wap")
        self.session._pump(0.5)
        self.assertNotIn(
            "refused, signed but verified by no trusted key: priv-probe",
            self.session.syslog_tail(1 << 20),
        )

    def test_an_allowed_package_is_allowed(self):
        path = "/examples/probes/hello_untrusted.wap"
        status, trust, _size, key = self.verify(path)
        self.assertEqual((status, trust), ("none", "invalid"))
        self.assertNotIn(key, (NO_KEY, *self.keys.values()))
        start = self.session.send_command(f"trust allow {path}", timeout_s=30)
        if not self.session.expect_from(start, b"may now start", timeout_s=30):
            self.fail(f"trust allow failed\n--- tail ---\n{self.session.tail()}\n")
        self.assertEqual(self.verify(path)[:2], ("none", "allowed"))

    def test_what_is_not_a_package_is_refused(self):
        self.assertEqual(
            self.verify("/wasmos/apps/no_such.wap")[0], "proc_pm.VERIFY_READ"
        )
        self.assertEqual(
            self.verify("/wasmos/system/keys/system.pem")[0],
            "proc_pm.VERIFY_NOT_PACKAGE",
        )

    def test_malformed_requests_are_refused(self):
        cases = {
            "version": "proc_pm.VERIFY_BAD_DESC",
            "nopath": "proc_pm.VERIFY_BAD_DESC",
            "longpath": "proc_pm.VERIFY_BAD_DESC",
            "pathinside": "proc_pm.VERIFY_BAD_DESC",
            "pathpast": "proc_pm.VERIFY_BAD_DESC",
            "small": "proc_pm.VERIFY_BAD_DESC",
            "notlent": "proc_pm.CALLER_FSBUF",
            "readonly": "proc_pm.CALLER_FSBUF",
        }
        for case, status in cases.items():
            start = self.session.send_command(
                f"spawn /examples/probes/open_probe badverify {case}"
            )
            needle = f"[test] open_probe badverify {case} status={status}".encode()
            if not self.session.expect_from(start, needle, timeout_s=60):
                self.fail(
                    f"the {case} request was not refused as {status}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )


if __name__ == "__main__":
    unittest.main()
