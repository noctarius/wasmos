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

from qemu_test_framework import QemuSession, default_config

# One endpoint line: id, owner pid, owner name, kind, queued, waiters, select
# watch, refused sends, peer count.
ENDPOINT_LINE = re.compile(
    rb"^(\d+)\s+(\d+)\s+(\S+)\s+(msg|note)\s+(\d+)\s+(\d+)\s+(yes|no)\s+(\d+)\s+(\d+)\s*$",
    re.M,
)
PEER_LINE = re.compile(rb"^\s+-> (\d+)\s+(\d+|-)\s+(\S+)", re.M)


class LsipcTests(unittest.TestCase):
    """`lsipc` lists IPC endpoints, their owners and the peers each has sent to.

    The peers are the kernel's hangup record (docs/architecture/09-process-and-ipc.md),
    so a service that answers clients lists them under its reply endpoint, and
    `lsipc <pid>` narrows the listing to that process's endpoints.
    """

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run(self, cmd: str) -> bytes:
        start = self.session.send_command(cmd, timeout_s=20)
        if not self.session.expect_from(start, b"wamos> ", timeout_s=30):
            self.fail(
                f"no prompt after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        return bytes(self.session.buf[start:])

    def test_lists_every_endpoint_with_its_owner_and_peers(self):
        out = self._run("lsipc")
        lines = ENDPOINT_LINE.findall(out)
        self.assertTrue(lines, f"no endpoint lines.\n--- output ---\n{out[-4000:]!r}\n")
        ids = [int(line[0]) for line in lines]
        self.assertEqual(
            ids, sorted(set(ids)), "endpoints are listed once each, in id order"
        )
        total = re.search(rb"^(\d+) endpoint\(s\)", out, re.M)
        self.assertIsNotNone(total, f"no total line.\n{out[-2000:]!r}")
        self.assertEqual(
            int(total.group(1)), len(lines), "the total counts the listed lines"
        )

        owners = {line[2] for line in lines}
        self.assertIn(
            b"fs-manager", owners, "fs-manager's endpoints are listed by name"
        )
        self.assertTrue(
            any(int(line[8]) > 0 for line in lines if line[2] == b"fs-manager"),
            f"fs-manager has answered clients, so an endpoint of it has peers.\n{out[-4000:]!r}",
        )
        peers = PEER_LINE.findall(out)
        self.assertTrue(peers, "peer lines are printed under endpoints that have them")

    def test_a_pid_narrows_the_listing_to_its_endpoints(self):
        everything = self._run("lsipc")
        fs = [
            line
            for line in ENDPOINT_LINE.findall(everything)
            if line[2] == b"fs-manager"
        ]
        self.assertTrue(fs, f"fs-manager is listed.\n{everything[-4000:]!r}")
        pid = int(fs[0][1])

        out = self._run(f"lsipc {pid}")
        lines = ENDPOINT_LINE.findall(out)
        self.assertTrue(
            lines, f"`lsipc {pid}` lists fs-manager's endpoints.\n{out[-4000:]!r}"
        )
        self.assertTrue(
            all(int(line[1]) == pid for line in lines),
            f"only pid {pid}'s endpoints are listed.\n{out[-4000:]!r}",
        )
        self.assertEqual(
            {int(line[0]) for line in lines},
            {int(line[0]) for line in fs},
            "the narrowed listing holds exactly fs-manager's endpoints",
        )

    def test_an_unknown_pid_is_reported(self):
        out = self._run("lsipc 999999")
        self.assertIn(b"lsipc: no process 999999", out, f"{out[-2000:]!r}")


if __name__ == "__main__":
    unittest.main()
