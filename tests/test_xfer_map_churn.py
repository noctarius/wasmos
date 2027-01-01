"""Mapping and unmapping transfer buffers reuses linear memory.

The guest (examples/c/xfer_map_churn) replays a resizing libui window: 64
times it maps a fresh 1 MiB buffer and only then unmaps the previous one, so
two windows are live whenever a new one is placed. It reports the lowest
offset and the highest window end it saw. WARP keeps a window arena
-- the linear memory it raised the formal size over to hold windows -- and
places a new window in a free part of it before raising the formal size again
(docs/architecture/06-memory-management.md, "Pinned VA Arena"). So all 64
rounds must map, and the span must stay within a few windows.

Regression: #418 -- placement never reused an unmapped window's range: every
window landed above all earlier ones (measured: +1.06 MiB per 1 MiB map), so a
resizing libui window climbed its linear memory until mapping failed, and
before #417 that panicked the kernel.

`xfer_map_churn release` releases each buffer without unmapping it. The
release revokes the owner's window and, being the owner's own act, frees its
range (docs/architecture/12-dma-transfers.md, "CPU windows"), so the span
holds the same bound.

Regression: #1084 -- revoked windows stay reserved until unmap; an owner's
release that did not also free its own window would leave every released
buffer's range reserved, and the release run would climb.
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

SPAN = re.compile(rb"\[test\] xfer map churn span (\d+) (\d+) rounds (\d+)\r?\n")
ROUNDS = 64
WINDOW = 1024 * 1024
# Two live windows, plus page-alignment slack for each placement.
SPAN_LIMIT = 4 * WINDOW


class XferMapChurnTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_resizing_windows_reuse_linear_memory(self):
        """All rounds map, and the windows stay within a few window sizes."""
        self._run_churn("")

    def test_a_release_without_unmap_frees_the_owners_window(self):
        """Releasing without unmapping reuses linear memory just the same."""
        self._run_churn(" release")

    def _run_churn(self, args):
        mark = self.session.mark()
        self.session.send(f"spawn /examples/probes/xfer_map_churn{args}")
        self.assertTrue(
            self.session.expect_from(mark, SPAN, timeout_s=90),
            f"the probe never reported\n--- tail ---\n{self.session.tail()}\n",
        )
        match = SPAN.search(bytes(self.session.buf[mark:]))
        lowest, highest_end, rounds = (int(match.group(i)) for i in (1, 2, 3))
        self.assertEqual(
            rounds,
            ROUNDS,
            f"a map failed after {rounds} rounds\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertLessEqual(
            highest_end - lowest,
            SPAN_LIMIT,
            f"windows spanned {highest_end - lowest} bytes over {rounds} rounds: "
            "unmapped windows were not reused",
        )


if __name__ == "__main__":
    unittest.main()
