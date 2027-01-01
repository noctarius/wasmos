"""A package is granted privileged capabilities only when it is signed with the
build's key, and only for a requester entitled to hand them out.

Regression: 2026-11-26-manifest-grants-itself-privilege -- the kernel granted
whatever a package's manifest named. Any process could write a .wap declaring
spawn.grant, svc.control or system.control to a writable volume (/boot, /user
and /wfs all are) and spawn it, or spawn a privileged utility such as `svc` as
a deputy and steer it with arguments of its choosing.

priv_probe declares svc.control and reports that it started. The build packs
it signed (priv_probe.wap), unsigned (priv_unsigned.wap), and signed then
altered by one byte (priv_tampered.wap), which is refused outright: a
signature no trusted key verifies stops the spawn. priv_deputy exits only ipc.basic and
asks for priv_probe to be spawned; `priv_deputy exit` asks and exits without
waiting for the answer. The shell holds svc.control, so it may start
the signed probe; nothing else here may. priv_rsa and priv_rsa_untrusted are
the probe signed with RSA-PSS keys: one the keyring trusts (rsa-test.pem), one
it does not. r0unsig and r0pub are the ring-0 native probe (r0probe) unsigned
and signed with the build's app key: the kernel runs a ring-0 native image only
when the system key signed it.
"""

import os
import sys
import time
import unittest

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
    requires_package,
    system_tree_dir,
)


def requires_rsa_test_key(test):
    """Skip a case the build has no RSA test key for (WASMOS_TEST_SIGNING_KEYS
    off): it installs /wasmos/system/keys/rsa-test.pem only when that is on. A
    tree configured with it and missing the key lacks a build output
    (requires_build_output)."""
    if not build_config_enabled("WASMOS_TEST_SIGNING_KEYS"):
        return unittest.skip("WASMOS_TEST_SIGNING_KEYS is off")(test)
    key = os.path.join(system_tree_dir(), "system", "keys", "rsa-test.pem")
    return requires_build_output(key, reason="the RSA test key is not staged")(test)


STARTED = b"[priv-probe] started"
UNSIGNED = b"[pm] refused svc.control to priv-probe: the image is not signed"
REQUESTER = b"[pm] refused svc.control to priv-probe: the requester holds neither"
APP_START_FAILED = b"[pm] app start failed"
DEPUTY_REFUSED = b"[priv-deputy] spawn refused proc_spawn.CAP_NOT_GRANTABLE"
EXEC_REFUSED = b"exec failed: declares a capability it cannot be given here"
INVALID = b"[wasmos-app] refused, signed but verified by no trusted key: priv-probe"
SYSTEM_ONLY = (
    b"[pm] refused svc.control to priv-probe: only the system key grants it, "
    b"and the image is a publisher's"
)

# A ring-0 native image below SYSTEM trust (wasmos_app_refuse_untrusted), and
# the shell's report of the spawn's answer, proc_spawn.RING0_NOT_SYSTEM
# (abi/errors.yaml), from wasmos_strerror.
RING0_REFUSED = b"[wasmos-app] refused, a ring-0 native image not signed with the system key: r0probe"
RING0_EXEC_REFUSED = b"failed: the package is a native image for the ring-0 loader"
R0PROBE_RAN = b"[r0probe]"


class SignedPackagesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _log_since(self, start: int, syslog_start: int) -> bytes:
        # The probe's line and the refusals are kernel log, which may also or
        # only reach the kernel-log port. Pumping the session moves pending
        # serial output into buf; syslog_tail reads its own file.
        self.session._pump(0.25)
        return (
            bytes(self.session.buf[start:])
            + self.session.syslog_tail(1 << 20)[syslog_start:].encode()
        )

    def _wait_for(self, start: int, syslog_start: int, needle: bytes) -> bytes:
        deadline = time.time() + 20
        log = self._log_since(start, syslog_start)
        while needle not in log and time.time() < deadline:
            log = self._log_since(start, syslog_start)
        return log

    def _run(
        self, command: str, expect: bytes, refused: bool = False, by_shell: bool = False
    ) -> None:
        syslog_start = len(self.session.syslog_tail(1 << 20))
        start = self.session.send_command(command, timeout_s=20)
        log = self._wait_for(start, syslog_start, expect)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertTrue(expect in log, f"`{command}`: no {expect!r}.\n{tail}")
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after `{command}`.\n{tail}",
        )
        if refused:
            # The refusal is the spawn's answer (#552): no child is created,
            # so none starts and none fails its start.
            log = self._log_since(start, syslog_start)
            self.assertFalse(
                STARTED in log, f"`{command}`: {STARTED!r} appeared.\n{tail}"
            )
            self.assertFalse(
                APP_START_FAILED in log,
                f"`{command}`: a child was created and failed its start.\n{tail}",
            )
        if by_shell:
            # The shell itself was the requester: it was answered with the
            # refusal and says why.
            self.assertTrue(
                self.session.expect_from(start, EXEC_REFUSED, timeout_s=5),
                f"`{command}`: the shell did not report the refusal.\n{tail}",
            )

    def test_a_signed_package_from_an_entitled_requester_starts(self):
        self._run("priv_probe", STARTED)

    def test_an_unsigned_package_gets_no_privilege(self):
        self._run("priv_unsigned", UNSIGNED, refused=True, by_shell=True)

    def test_an_altered_package_does_not_start(self):
        # Regression: 2026-11-28-signed-invalid-starts -- an altered signed
        # package started, merely unprivileged. The spawn is now refused before
        # any child exists, so there is no failed start to wait for.
        syslog_start = len(self.session.syslog_tail(1 << 20))
        start = self.session.send_command("priv_tampered", timeout_s=20)
        log = self._wait_for(start, syslog_start, INVALID)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertTrue(INVALID in log, f"the altered package was not refused.\n{tail}")
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after the refused spawn.\n{tail}",
        )
        self.assertFalse(STARTED in self._log_since(start, syslog_start), tail)

    def test_a_publisher_package_gets_no_critical_kind(self):
        # Regression: 2026-11-28-publisher-grants -- any trusted signature
        # granted every capability the manifest declared. priv_publisher is
        # priv_probe signed with the build's app key, which the keyring
        # registered: it is trusted, and its svc.control is refused.
        self._run("priv_publisher", SYSTEM_ONLY, refused=True, by_shell=True)

    @requires_rsa_test_key
    def test_an_rsa_signed_package_is_a_publishers(self):
        # Regression: 2026-11-28-rsa-keys-skipped -- an RSA signature was
        # verified by no key, so the package was refused outright. Signed with
        # the trusted RSA test key, the probe starts as a publisher's: its
        # svc.control is refused for that reason and no other.
        self._run("priv_rsa", SYSTEM_ONLY, refused=True, by_shell=True)

    @requires_rsa_test_key
    def test_an_rsa_signature_from_an_untrusted_key_does_not_start(self):
        syslog_start = len(self.session.syslog_tail(1 << 20))
        start = self.session.send_command("priv_rsa_untrusted", timeout_s=20)
        log = self._wait_for(start, syslog_start, INVALID)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertTrue(
            INVALID in log, f"the untrusted package was not refused.\n{tail}"
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after the refused spawn.\n{tail}",
        )
        self.assertFalse(STARTED in self._log_since(start, syslog_start), tail)

    def _ring0_refused(self, image: str) -> None:
        syslog_start = len(self.session.syslog_tail(1 << 20))
        command = f"/examples/probes/{image}.wap"
        start = self.session.send_command(command, timeout_s=20)
        log = self._wait_for(start, syslog_start, RING0_REFUSED)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertTrue(RING0_REFUSED in log, f"`{command}` was not refused.\n{tail}")
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after `{command}`.\n{tail}",
        )
        log = self._log_since(start, syslog_start)
        self.assertTrue(
            RING0_EXEC_REFUSED in log, f"the shell did not report the refusal.\n{tail}"
        )
        self.assertFalse(R0PROBE_RAN in log, f"`{command}` ran.\n{tail}")
        self.assertFalse(
            APP_START_FAILED in log, f"`{command}` created a child.\n{tail}"
        )

    @requires_package("/examples/probes/r0unsig.wap")
    def test_an_unsigned_ring0_native_image_does_not_start(self):
        """Regression: #838 -- an unsigned package flagged NATIVE with
        native_abi 0, spawned by path, ran its image in ring 0 / EL1."""
        self._ring0_refused("r0unsig")

    @requires_package("/examples/probes/r0pub.wap")
    def test_a_publisher_ring0_native_image_does_not_start(self):
        """Regression: #838 -- a publisher's signature is not the system
        key's: its ring-0 native image is refused too."""
        self._ring0_refused("r0pub")

    def test_a_requester_cannot_hand_out_what_it_does_not_hold(self):
        self._run("priv_deputy", REQUESTER, refused=True)

    def test_the_requester_is_told_its_spawn_was_refused(self):
        """Regression: #552 -- a package's capabilities were granted when its
        process first ran, after the spawn had been answered with a pid, so a
        requester whose grant was refused was told the child started. The
        workbench's Applications menu reported a started terminal that never
        ran."""
        self._run("priv_deputy", DEPUTY_REFUSED, refused=True)

    def test_a_requester_that_exits_at_once_hands_out_nothing(self):
        # Regression: PR #88 review -- the requester's capabilities were read
        # when the child was created, after the process manager's filesystem
        # read, and a requester whose app had returned by then had lost its app
        # slot while its process still existed, so it was taken for the kernel,
        # which holds everything.
        # The requester may be gone before the process manager takes the
        # request, which then spawns nothing; either that or a refusal is
        # correct. Whether its exit lands inside the window the regression
        # needed -- after the request was taken, before the child started --
        # is timing, so this case can catch the regression but not always. The
        # outcome is read once the prompt is back and a settle window passed.
        syslog_start = len(self.session.syslog_tail(1 << 20))
        start = self.session.send_command("priv_deputy exit", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after `priv_deputy exit`.\n{self.session.tail()}\n",
        )
        deadline = time.time() + 10
        log = self._log_since(start, syslog_start)
        while time.time() < deadline and REQUESTER not in log:
            log = self._log_since(start, syslog_start)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertFalse(
            STARTED in log, f"the exited requester's child started.\n{tail}"
        )
        self.assertFalse(
            APP_START_FAILED in log,
            f"the exited requester's spawn created a child.\n{tail}",
        )


if __name__ == "__main__":
    unittest.main()
