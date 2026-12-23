"""The keyring registers the trusted package-signing keys at boot.

The keyring service (src/services/keyring) lists /boot/system/keys, reads each
PEM file and registers its Ed25519 or RSA key with the kernel; only then does it
register its name, which sysinit waits for before starting anything signed with
a publisher's key. The build installs its system key (system.pem), its app key
(apps.pem) and an RSA test key (rsa-test.pem) there, and signs the examples/ apps
that ask only for app kinds with the app key.

Regression: 2026-11-28-keyring -- the kernel trusted no key but the system key
compiled into it, so a package signed with any other key, the build's own app
key included, was refused.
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
    build_config_enabled,
    default_config,
    requires_build_output,
)


def requires_rsa_test_key(test):
    """Skip a case the build has no RSA test key for: it installs
    /boot/system/keys/rsa-test.pem only with WASMOS_TEST_SIGNING_KEYS, which
    needs the priv_probe fixtures (WASMOS_PROBE_PRIV_PROBE). A tree configured
    with it and missing the key lacks a build output (requires_build_output)."""
    if not build_config_enabled("WASMOS_TEST_SIGNING_KEYS"):
        return unittest.skip("the tree installs no RSA test key")(test)
    key = os.path.join(default_config().esp_dir, "system", "keys", "rsa-test.pem")
    return requires_build_output(key, reason="the RSA test key is not staged")(test)


TRUSTED = re.compile(r"\[keyring\] trusted (Ed25519|RSA) key ([0-9a-f]{32}): (\S+)")
HELLO_OK = b"Hello from C"


class KeyringTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _log(self) -> str:
        return self.session.buf.decode("utf-8", "replace") + self.session.syslog_tail(
            1 << 20
        )

    def test_the_build_keys_are_registered_at_boot(self):
        log = self._log()
        files = {name: (alg, key_id) for alg, key_id, name in TRUSTED.findall(log)}
        self.assertIn(
            "apps.pem", files, f"the app key was not registered\n{log[-3000:]}"
        )
        # The system key is compiled in: reported as such, not counted.
        # Regression: PR #102 review -- it was counted, so "ready, 2 key(s)"
        # claimed a key the kernel's table never held.
        self.assertNotIn("system.pem", files)
        self.assertIn(
            "[keyring] the system key, compiled into the kernel: system.pem", log
        )
        self.assertEqual(files["apps.pem"][0], "Ed25519")

    @requires_rsa_test_key
    def test_an_rsa_key_is_registered_at_boot(self):
        # Regression: 2026-11-28-rsa-keys-skipped -- the keyring recognised an
        # RSA key and skipped it, so a package signed with one was refused.
        log = self._log()
        files = {name: alg for alg, _key_id, name in TRUSTED.findall(log)}
        self.assertEqual(
            files.get("rsa-test.pem"),
            "RSA",
            f"the RSA test key was not registered\n{log[-3000:]}",
        )
        self.assertIn("[keyring] ready, 2 key(s) registered", log)

    def test_an_app_signed_with_the_app_key_runs(self):
        # hello_c asks only for ipc.basic, so the build signs it with the app
        # key; without the keyring the kernel would refuse it.
        start = self.session.send_command("spawn /boot/apps/hello_c", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, HELLO_OK, timeout_s=30),
            f"hello_c did not run\n--- tail ---\n{self.session.tail()}",
        )
        self.assertNotIn(
            "refused, signed but verified by no trusted key: hello-c", self._log()
        )


class KeyringWithoutKeysTest(unittest.TestCase):
    """Regression: PR #102 review -- without /boot/system/keys the keyring ended
    before registering its name, so the required unit failed and sysinit's
    `wait-svc keyring` held the boot for its whole timeout. The keys are
    optional: the keyring now offers its service with none."""

    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="wasmos-nokeys-")
        esp = os.path.join(self.root, "esp")
        shutil.copytree(default_config().esp_dir, esp)
        shutil.rmtree(os.path.join(esp, "system", "keys"))
        self.session = QemuSession(
            replace(default_config(), esp_dir=esp, isolate_esp=False),
            timeout_s=180,
            echo=True,
        )

    def tearDown(self):
        try:
            self.session.send("halt")
        except RuntimeError:
            pass  # the guest is already gone; its failure is the test's result
        self.session.close()
        shutil.rmtree(self.root, ignore_errors=True)

    def test_the_keyring_is_ready_without_a_key_directory(self):
        self.session.start()
        self.session.require_prompt()
        log = self.session.buf.decode("utf-8", "replace") + self.session.syslog_tail(
            1 << 20
        )
        self.assertIn("[keyring] no /boot/system/keys directory", log)
        self.assertIn("[keyring] ready, 0 key(s) registered", log)


if __name__ == "__main__":
    unittest.main()
