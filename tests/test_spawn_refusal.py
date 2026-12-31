"""A refused watched spawn tells its spawner why, in the descriptor the spawner
owns.

Regression: #617 -- the process manager answered every failed step of a spawn
with one code, and a watched spawn's descriptor carried nothing back on a
refusal. It now writes the cause chain into the descriptor's
error_flags/error_chain (wasmos_spawn_watch_desc_t;
docs/architecture/09-process-and-ipc.md, "Watched Spawn").

spawn_refusal (examples/c/spawn_refusal) asks for a watched spawn of the path it
is given and prints the chain it reads from its own buffer, frame by frame with
each frame's origin: "[spawn-refusal] refused <arg1> chain <domain.CODE>@<pid>
... flags <n>". The reply's code word has no origin, so a frame with the process
manager's pid can only have come from the descriptor.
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

from qemu_test_framework import QemuSession, default_config

REFUSED = re.compile(rb"\[spawn-refusal\] refused (\S+) chain (.+?) flags (\d+)\r?\n")


class SpawnRefusalTest(unittest.TestCase):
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

    def _refusal(self, path: str) -> re.Match:
        syslog_start = len(self.session.syslog_tail(1 << 20))
        start = self.session.send_command(f"spawn_refusal {path}", timeout_s=20)
        deadline = time.time() + 20
        match = None
        while match is None and time.time() < deadline:
            self.session._pump(0.25)
            log = (
                bytes(self.session.buf[start:])
                + self.session.syslog_tail(1 << 20)[syslog_start:].encode()
            )
            match = REFUSED.search(log)
        tail = f"--- tail ---\n{self.session.tail()}\n"
        self.assertIsNotNone(match, f"spawn_refusal reported no refusal.\n{tail}")
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after spawn_refusal.\n{tail}",
        )
        return match

    def test_a_refusal_writes_its_chain_into_the_descriptor(self):
        # A script without a "#!" line is neither a package nor anything an exec
        # handler claims: a step of the process manager's own, with no cause.
        match = self._refusal("/wasmos/system/sysinit.rc")
        head, chain, flags = match.group(1), match.group(2), match.group(3)
        self.assertEqual(head, b"proc_spawn.BAD_PACKAGE")
        frames = chain.split(b" <- ")
        self.assertEqual(len(frames), 1, f"unexpected cause frames: {chain!r}")
        name, _, origin = frames[0].partition(b"@")
        self.assertEqual(name, head, "chain[0] is the reply's code")
        self.assertNotEqual(
            origin, b"0", "the frame names the process manager as its origin"
        )
        self.assertEqual(flags, b"0")

    def test_a_spawn_shown_verified_is_refused_when_the_package_is_not(self):
        """A watched spawn carrying SPAWN_WATCH_FLAG_VERIFIED -- the launch of a
        package the user was shown as verified -- is refused with
        proc_spawn.NOT_VERIFIED when the package verifies as neither SYSTEM nor
        PUBLISHER, and nothing starts (#974). reg_unsigned.wap is the launch
        probe, unsigned; signed with the build's app key the same probe
        starts."""
        before = len(self.session.buf)
        match = self._refusal("--verified /wasmos/examples/reg_unsigned.wap")
        self.assertEqual(match.group(1), b"proc_spawn.NOT_VERIFIED")
        self.assertEqual(
            match.group(2).split(b" <- ")[0].partition(b"@")[0],
            b"proc_spawn.NOT_VERIFIED",
            "chain[0] is the reply's code",
        )
        self.session._pump(2.0)
        self.assertNotIn(
            b"[test] launch_probe argv=",
            bytes(self.session.buf[before:]),
            "the refused package ran",
        )
        start = self.session.send_command(
            "spawn_refusal --verified /wasmos/examples/launch_probe.wap", timeout_s=20
        )
        self.assertTrue(
            self.session.expect_from(start, b"[test] launch_probe argv=", timeout_s=30),
            f"a publisher's package shown verified did not start\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()
