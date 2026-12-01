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

HELD_PATH = "/lsof-held"
HELD_COUNT = 3
# One open file: owner pid, owner name, fd, path.
FILE_LINE = re.compile(rb"^\s*(\d+) (\S+)\s+(\d+) (\S+)\s*$", re.M)


class LsofTests(unittest.TestCase):
    """`lsof` lists the files processes hold open, by the path they opened.

    The listing is fs-manager's own record of every fd it handed out
    (FSMGR_IPC_LIST_OPEN_REQ), so a process holding files shows each one with
    the fd it knows it by, and `lsof <pid>` narrows the listing to it.
    """

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        start = cls.session.send_command(
            f"spawn fs_leave_open {HELD_PATH} {HELD_COUNT} hold", timeout_s=20
        )
        if not cls.session.expect_from(start, b"fs-leave-open: holding", timeout_s=30):
            raise RuntimeError(
                f"the holder never opened its files.\n--- tail ---\n{cls.session.tail()}"
            )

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

    def _held(self, out: bytes):
        return [
            line for line in FILE_LINE.findall(out) if line[3] == HELD_PATH.encode()
        ]

    def test_lists_a_held_file_by_its_path_and_fd(self):
        out = self._run("lsof")
        held = self._held(out)
        self.assertEqual(
            len(held),
            HELD_COUNT,
            f"each open of {HELD_PATH} is listed once.\n{out[-4000:]!r}",
        )
        self.assertEqual(
            {line[1] for line in held},
            {b"fs-leave-open"},
            "the files are listed under the process that holds them",
        )
        fds = sorted(int(line[2]) for line in held)
        self.assertEqual(len(set(fds)), HELD_COUNT, "each with its own fd")
        self.assertTrue(all(fd >= 3 for fd in fds), "fds start above stdio")

    def test_a_pid_narrows_the_listing_to_its_files(self):
        held = self._held(self._run("lsof"))
        self.assertTrue(held, "the holder's files are listed")
        pid = int(held[0][0])
        out = self._run(f"lsof {pid}")
        lines = FILE_LINE.findall(out)
        self.assertEqual(
            len(lines),
            HELD_COUNT,
            f"`lsof {pid}` lists the holder's files.\n{out[-2000:]!r}",
        )
        self.assertTrue(
            all(int(line[0]) == pid for line in lines), "and no other process's"
        )

    def test_an_unknown_pid_is_reported(self):
        out = self._run("lsof 999999")
        self.assertIn(b"lsof: no process 999999", out, f"{out[-2000:]!r}")


if __name__ == "__main__":
    unittest.main()
