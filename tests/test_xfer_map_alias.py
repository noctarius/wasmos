"""Does a guest's xfer-buffer mapping alias the buffer's own frames?

`xfer_buffer_map` promises that an owned buffer's bytes are "directly
addressable" at the returned linear-memory offset. Whether that holds for a
GUEST depends on the runtime's linear-memory model: under WARP the guest's
linear memory is the mapped frames, through both the kernel alias and the
ring-3 alias the guest runs against. That is what lets a guest skip a
write-back call.

Every graphics client depends on that promise holding for a guest, so
this pins it rather than assuming it. The probe is deterministic -- the mapping
either aliases or it does not -- and both directions are asserted separately so a
failure says which half broke:

    guest -> frames   a compositor reading an app's surface would see stale
                      pixels if this fails
    frames -> guest   an app reading a buffer a service filled would see stale
                      data if this fails

A MISSING report means a guest would need an explicit write-back, against the
xfer_buffer_map contract every graphics client relies on.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config


class XferMapAliasTest(unittest.TestCase):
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

    def test_a_guest_mapping_aliases_the_buffers_frames(self):
        """A guest's own mapping of an xfer buffer is the buffer, both ways."""
        assert self.session is not None

        # mark() before send, then expect_from(), so this test reads only output
        # its own command produced. A bare expect() scans forward from wherever
        # the stream happens to sit and would consume what a later test needs.
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_map_alias")

        if not self.session.expect_from(
            mark, b"[test] xfer map alias done", timeout_s=60
        ):
            self.fail(
                "the probe never finished -- it did not reach its own exit, so "
                "neither direction was measured.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )

        # Both halves are already in the buffer by now, since the probe prints
        # them before its done marker; expect_from searches from `mark` without
        # consuming, so the same mark serves every assertion.
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer map alias guest-to-frames ok", timeout_s=5
            ),
            "writes THROUGH the mapping did not reach the buffer's frames, so a "
            "guest that draws into a mapped buffer publishes nothing and a "
            "compositor would composite stale pixels.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer map alias frames-to-guest ok", timeout_s=5
            ),
            "a kernel-side write to the buffer was not visible through the "
            "mapping, so a guest reading a mapped buffer sees stale data."
            "\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_b_an_offset_past_the_buffer_is_refused(self):
        """An offset that wraps a 32-bit bound is RANGE, both directions.

        Regression: 2026-11-29-warp-xfer-offset-wrap -- WARP checked
        `offset + len` in 32 bits, so offset -1 (0xFFFFFFFF) wrapped past the
        bound and a guest read or wrote kernel memory ~4 GiB beyond its own
        transfer buffer.
        """
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_map_alias")
        if not self.session.expect_from(
            mark, b"[test] xfer map alias done", timeout_s=60
        ):
            self.fail(
                "the probe never finished; an unchecked copy at offset -1 can "
                "fault in the kernel.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )
        for direction in (b"read", b"write"):
            self.assertTrue(
                self.session.expect_from(
                    mark, b"[test] xfer range " + direction + b" refused", timeout_s=5
                ),
                f"xfer_buffer_{direction.decode()} at offset -1 was not refused "
                "with xfer_buffer.RANGE, so the bound wrapped and the kernel "
                "copied outside the buffer.\n--- tail ---\n"
                f"{self.session.tail()}\n",
            )
        # Regression: 2026-11-29-xfer-check-order -- checking the offset before
        # the buffer answered RANGE instead of NOT_FOUND.
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer range unknown buffer not found", timeout_s=5
            ),
            "a read naming an unknown buffer at offset -1 did not report "
            "xfer_buffer.NOT_FOUND, so the offset is checked before the buffer."
            "\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_c_the_heap_grows_past_a_live_mapping(self):
        """Memory malloc returns never overlaps a mapped buffer's window.

        Regression: 2026-11-30-heap-grows-through-overlay -- the kernel commits
        linear memory up to a mapping's end when it places one, so the heap's
        next memory.grow returns pages ABOVE the window; libc's malloc assumed
        its pages continued where its own ended and walked through the window.
        Doom's zone shared pages with its window surface and the engine trapped
        out of bounds one frame after it started.
        """
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_map_alias")
        if not self.session.expect_from(
            mark, b"[test] xfer map alias done", timeout_s=60
        ):
            self.fail(
                "the probe never finished; a heap block inside the mapping can "
                "corrupt the probe itself.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer map heap skips mapping ok", timeout_s=5
            ),
            "a heap block allocated while a buffer was mapped overlapped the "
            "mapping, or the heap never climbed past it, so an app that maps a "
            "surface and then allocates draws into its own heap.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_d_an_unmapped_window_no_longer_reaches_the_buffer(self):
        """A write through an unmapped window stays in the guest's own memory.

        Regression: #141 -- xfer_buffer_unmap left the window mapped: the kernel
        alias was restored but never the ring-3 alias the guest runs against. A guest
        kept writing into a buffer it had unmapped, and after a release into
        frames the allocator had handed to someone else.
        """
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_map_alias")
        if not self.session.expect_from(
            mark, b"[test] xfer map alias done", timeout_s=60
        ):
            self.fail(
                "the probe never finished.\n--- tail ---\n" f"{self.session.tail()}\n"
            )
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer unmap detaches ok", timeout_s=5
            ),
            "a write through the unmapped window reached the buffer's frames, "
            "so xfer_buffer_unmap left the overlay mapped.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )

    def test_e_releasing_a_mapped_buffer_detaches_its_window(self):
        """A release detaches the owner's window before the frames can be reused.

        Regression: #440 -- release tore the object down but not the window,
        which kept aliasing the released buffer until the process exited.
        """
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /examples/probes/xfer_map_alias")
        if not self.session.expect_from(
            mark, b"[test] xfer map alias done", timeout_s=60
        ):
            self.fail(
                "the probe never finished.\n--- tail ---\n" f"{self.session.tail()}\n"
            )
        self.assertTrue(
            self.session.expect_from(
                mark, b"[test] xfer release detaches ok", timeout_s=5
            ),
            "the window of a released buffer still reached its frames, so a "
            "guest can read and write memory the allocator has given to "
            "someone else.\n--- tail ---\n"
            f"{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()
