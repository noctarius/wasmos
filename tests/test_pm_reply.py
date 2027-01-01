"""The process manager's replies reach a client whose endpoint is full, and one
endpoint cannot be owed replies without limit.

The guest (examples/c/pm_reply_probe) fills its own endpoint, asks the process
manager, and only then drains: the reply must arrive behind the 32 messages
(docs/architecture/09-process-and-ipc.md, "Reserved Replies"). A second endpoint
asks without ever draining: its requests are admitted until it is owed
IPC_REPLIES_OWED_MAX replies (plus what was already queued at the process
manager), then refused with IPC_ERR_FULL, and the refusal holds once the process
manager has caught up -- so a client cannot grow kernel memory by flooding. A
third endpoint is answered meanwhile, and when the second drains, every request
it had admitted was answered. A fourth endpoint, full, asks for answers the
process manager gives later -- a PROC_IPC_SPAWN_PATH, answered once the package
is read, and a PROC_IPC_WAIT on that child, answered once it exits -- and both
must arrive behind its 32 messages.

Regression: #137 -- the process manager sent each reply once and gave up on
IPC_ERR_FULL, so a client whose endpoint was momentarily full never received its
answer and waited forever (a libui window that never opened).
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

# src/kernel/include/ipc.h
IPC_QUEUE_DEPTH = 32
IPC_REPLIES_OWED_MAX = 32

FULL_QUEUE = re.compile(
    rb"\[test\] pm reply full-queue: filled=(-?\d+) asked=(-?\d+) fills=(-?\d+) reply=(\w+)"
)
BOUND = re.compile(
    rb"\[test\] pm reply bound: accepted=(-?\d+) refused=(\w+) rc=(-?\d+)"
)
OTHER = re.compile(rb"\[test\] pm reply other: asked=(-?\d+) reply=(\w+)")
DRAINED = re.compile(
    rb"\[test\] pm reply drained: fills=(-?\d+) replies=(-?\d+) accepted=(-?\d+)"
)
RESEND = re.compile(rb"\[test\] pm reply resend: asked=(-?\d+) reply=(\w+)")
DEFERRED = re.compile(
    rb"\[test\] pm reply deferred: spawn-asked=(-?\d+) fills=(-?\d+) spawn=(\w+) "
    rb"wait-asked=(-?\d+) fills=(-?\d+) wait=(\w+)"
)
DONE = b"[test] pm reply done"
PANIC = b"KERNEL PANIC"


class PmReplyTest(unittest.TestCase):
    session = None
    output = b""

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=200, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        mark = cls.session.mark()
        cls.session.send("spawn /examples/probes/pm_reply_probe")
        cls.ended = cls.session.expect_from(mark, DONE, timeout_s=120)
        cls.output = bytes(cls.session.buf[mark:])

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _line(self, pattern):
        self.assertNotIn(PANIC, self.output, "the kernel panicked")
        self.assertTrue(
            self.ended,
            f"the probe did not finish\n--- tail ---\n{self.session.tail()}\n",
        )
        found = pattern.search(self.output)
        self.assertIsNotNone(
            found,
            f"no line for {pattern.pattern!r}\n--- tail ---\n{self.session.tail()}\n",
        )
        return found

    def test_a_reply_reaches_a_client_whose_endpoint_is_full(self):
        """The reply to a request made from a full endpoint arrives once it drains."""
        line = self._line(FULL_QUEUE)
        self.assertEqual(int(line.group(1)), IPC_QUEUE_DEPTH, "the endpoint was full")
        self.assertEqual(int(line.group(2)), 0, "the request was sent")
        self.assertEqual(
            int(line.group(3)), IPC_QUEUE_DEPTH, "every earlier message arrived"
        )
        self.assertEqual(
            line.group(4),
            b"yes",
            "the process manager's reply to a client whose endpoint was full was lost",
        )

    def test_a_flooding_client_is_bounded_and_others_are_served(self):
        """Requests are refused past the bound; another client is answered meanwhile."""
        bound = self._line(BOUND)
        accepted = int(bound.group(1))
        self.assertEqual(
            bound.group(2),
            b"held",
            f"a client that never drains had {accepted} requests admitted with no refusal",
        )
        self.assertEqual(int(bound.group(3)), -3, "the refusal is IPC_ERR_FULL")
        self.assertGreater(
            accepted,
            IPC_REPLIES_OWED_MAX,
            "the bound admits IPC_REPLIES_OWED_MAX replies",
        )
        self.assertLessEqual(
            accepted,
            IPC_REPLIES_OWED_MAX + IPC_QUEUE_DEPTH + 1,
            "no more than the bound plus what the process manager had queued",
        )
        other = self._line(OTHER)
        self.assertEqual(int(other.group(1)), 0, "the other client's request was sent")
        self.assertEqual(other.group(2), b"yes", "the other client was answered")

    def test_every_admitted_request_is_answered(self):
        """Draining the flooded endpoint yields one reply per admitted request."""
        drained = self._line(DRAINED)
        self.assertEqual(
            int(drained.group(1)), IPC_QUEUE_DEPTH, "the fill messages arrived"
        )
        self.assertEqual(
            int(drained.group(2)),
            int(drained.group(3)),
            "every request the kernel admitted was answered",
        )
        resend = self._line(RESEND)
        self.assertEqual(int(resend.group(1)), 0, "a drained endpoint may ask again")
        self.assertEqual(resend.group(2), b"yes", "and is answered")

    def test_a_deferred_reply_reaches_a_full_client(self):
        """A spawn reply and a wait reply, each answered later, reach a full endpoint."""
        line = self._line(DEFERRED)
        self.assertEqual(int(line.group(1)), 0, "the spawn request was sent")
        self.assertEqual(
            int(line.group(2)), IPC_QUEUE_DEPTH, "every earlier message arrived"
        )
        self.assertEqual(
            line.group(3),
            b"yes",
            "the reply to a PROC_IPC_SPAWN_PATH, answered after the package read, "
            "was lost on a full endpoint",
        )
        self.assertEqual(int(line.group(4)), 0, "the wait request was sent")
        self.assertEqual(
            int(line.group(5)), IPC_QUEUE_DEPTH, "every earlier message arrived"
        )
        self.assertEqual(
            line.group(6),
            b"yes",
            "the reply to a PROC_IPC_WAIT, answered when the child exited, "
            "was lost on a full endpoint",
        )


if __name__ == "__main__":
    unittest.main()
