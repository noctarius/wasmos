"""fs-manager reads and writes only a buffer the requester itself lent it.

fs-manager holds grants from every client, so its own access to a buffer says
nothing about whose buffer it is. examples/c/fsmgr_grant_probe plays a client
that lends fs-manager a buffer (`lender`) and an ordinary, capability-less
application that names that buffer in its own requests (`attack`); the probe's
header lists the requests. fs-manager's own requests (FSMGR_IPC_*) and a WRITE
on a completion channel must be refused with fs.NOT_LENT; an FS_IPC_* request
sent as plain IPC is served to the process manager alone and must be refused
with fs.NOT_AUTHORIZED before the buffer is looked at. The lender's marker must
be whole afterwards.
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

from qemu_test_framework import QemuSession, default_config

PROBE = "/examples/probes/fsmgr_grant_probe"
# How long the lender keeps its marker before checking it: the attacks run in
# between, each a module start, generous under TCG.
LENDER_MS = 60000

# Requests that write the named buffer, then requests that only read it.
WRITING_OPS = ("mounts", "listopen", "chdir", "fdread")
READING_OPS = ("mountwait", "mount", "umount", "fdwrite", "chanwrite")
# A channel READ whose attached target is another client's buffer writes it.
WRITING_OPS = WRITING_OPS + ("chanread",)
# Concurrent MOUNT_WAITs the waits case holds: more than a fixed table of four.
MOUNT_WAITS = 8
# The plain-IPC FS_IPC_* requests among them: refused fs.NOT_AUTHORIZED.
UNAUTHORIZED_OPS = ("chdir", "fdread", "fdwrite")


class FsmgrClientGrantTest(unittest.TestCase):
    session = None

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

    def _tail(self) -> str:
        assert self.session is not None
        return f"\n--- tail ---\n{self.session.tail()}\n"

    def _start_lender(self, tag: str) -> "tuple[int, int, int]":
        """Start a lender; return (mark, its buffer id, its grant to fs-manager)."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send(f"spawn {PROBE} lender {tag} {LENDER_MS}")
        pattern = re.compile(
            rb"\[fgp\] lender " + tag.encode() + rb" bid=(\d+) borrow=(\d+)\r?\n"
        )
        if not self.session.expect_from(mark, pattern, timeout_s=60):
            self.fail(f"lender {tag} never lent its buffer{self._tail()}")
        found = pattern.search(self.session.buf[mark:])
        return mark, int(found.group(1)), int(found.group(2))

    def _attack(self, bid: int, borrow: int, op: str) -> bytes:
        """Run one attack; return what fs-manager's answer was."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send(f"spawn {PROBE} attack {bid} {borrow} {op}")
        pattern = re.compile(rb"\[fgp\] attack " + op.encode() + rb" ([^\r\n]+)\r?\n")
        if not self.session.expect_from(mark, pattern, timeout_s=60):
            self.fail(f"attack {op} never finished{self._tail()}")
        return pattern.search(self.session.buf[mark:]).group(1)

    def _verdict(self, mark: int, tag: str) -> bytes:
        assert self.session is not None
        pattern = re.compile(
            rb"\[fgp\] lender " + tag.encode() + rb" (intact|altered[^\r\n]*)\r?\n"
        )
        if not self.session.expect_from(
            mark, pattern, timeout_s=LENDER_MS // 1000 + 60
        ):
            self.fail(f"lender {tag} never reported its marker{self._tail()}")
        return pattern.search(self.session.buf[mark:]).group(1)

    def _run(self, tag: str, ops: "tuple[str, ...]") -> None:
        mark, bid, borrow = self._start_lender(tag)
        answers = {op: self._attack(bid, borrow, op) for op in ops}
        verdict = self._verdict(mark, tag)
        for op, answer in answers.items():
            expected = b"refused-unauthorized" if op in UNAUTHORIZED_OPS else b"refused"
            with self.subTest(op=op):
                self.assertEqual(
                    answer,
                    expected,
                    f"fs-manager served {op} on another client's buffer: "
                    f"{answer!r}{self._tail()}",
                )
        self.assertEqual(
            verdict,
            b"intact",
            f"fs-manager wrote another client's buffer for {ops}{self._tail()}",
        )

    def test_a_requests_that_write_a_buffer_name_only_the_requesters_own(self):
        """QUERY_MOUNTS, LIST_OPEN, CHDIR, a plain-IPC fd READ and a channel fd
        READ naming a buffer another client lent fs-manager are refused --
        CHDIR and the plain-IPC READ, FS_IPC_* requests, as not authorized --
        and that buffer is left whole.

        Regression: #1172 -- QUERY_MOUNTS wrote the mount table, LIST_OPEN its
        listing and CHDIR the new working directory into whatever buffer the
        request named, through the grant of whichever client had lent it.
        """
        self._run("w", WRITING_OPS)

    def test_b_requests_that_read_a_buffer_name_only_the_requesters_own(self):
        """MOUNT_WAIT, MOUNT, UNMOUNT, a plain-IPC fd WRITE and a channel fd
        WRITE naming a buffer another client lent fs-manager are refused.

        Regression: #1172 -- MOUNT_WAIT, MOUNT and UNMOUNT read their
        descriptor or path out of whatever buffer the request named.
        """
        self._run("r", READING_OPS)

    def test_c_every_mount_wait_is_held(self):
        """fs-manager holds every MOUNT_WAIT whose mount does not exist, however
        many are outstanding: its table grows, and refuses one with
        fs.NO_CLIENT_SLOT only when the heap does (#1278). Eight from one
        probe, on top of the boot's own (the app registry's wait for
        /examples stays held in a boot without examples.img), exceed the four
        a fixed table held."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send(f"spawn {PROBE} waits {MOUNT_WAITS}")
        pattern = re.compile(rb"\[fgp\] waits n=(\d+) refused=(\d+) other=(\d+)\r?\n")
        if not self.session.expect_from(mark, pattern, timeout_s=60):
            self.fail(f"the waits probe never reported{self._tail()}")
        n, refused, other = pattern.search(self.session.buf[mark:]).groups()
        self.assertEqual(int(n), MOUNT_WAITS)
        self.assertEqual(
            (int(refused), int(other)),
            (0, 0),
            f"fs-manager refused or answered mount waits for paths nothing "
            f"mounts{self._tail()}",
        )


if __name__ == "__main__":
    unittest.main()
