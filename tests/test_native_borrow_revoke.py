"""A native service's borrowed mapping ends with its borrow.

gfx_compositor is a native service and maps every window surface an app lends
it (nd_xfer_buffer_map_borrowed). When the app releases a surface the
compositor still maps, the release revokes the borrow and the surface's frames
go back to the allocator; from then on the compositor's mapping must show
zeroed frames, never the released surface or whatever the frames hold next
(docs/architecture/12, "CPU windows").

examples/c/surface_revoke shows a window whose surface is one distinctive
colour, releases the surface without detaching it, and raises the window so
the compositor composites out of its mapping again. The colour must be on screen
before the release and gone after it.

Regression: #446 -- the native mapping took no frame reference and nothing
detached it on revoke, so the compositor kept compositing frames the allocator
had already freed: the released surface, or the next acquirer's bytes.
"""

import os
import sys
import tempfile
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

# FILL_PIXEL 0xFF1EE5A0 of surface_revoke.c, as RGB.
SURFACE_RGB = bytes((0x1E, 0xE5, 0xA0))
# The window is 96x64; most of it must be visible for "shown" to count.
SHOWN_MIN = 2000
# A handful of stray pixels may match by accident; a visible surface cannot.
GONE_MAX = 50
# How long the compositor gets to put a frame on screen after the marker
# that asked for it, scaled like every other harness deadline.
COMPOSITE_S = 30 * float(os.environ.get("WASMOS_TEST_TIMEOUT_SCALE", "1") or "1")


def read_ppm(path):
    """(width, height, rgb bytes) of a binary PPM screendump."""
    with open(path, "rb") as f:
        data = f.read()
    magic, dims, _maxval, pixels = data.split(b"\n", 3)
    if magic != b"P6":
        raise ValueError(f"not a binary PPM: {magic!r}")
    width, height = map(int, dims.split())
    return width, height, pixels


def count_rgb(pixels, rgb):
    count = 0
    start = pixels.find(rgb)
    while start != -1:
        if start % 3 == 0:
            count += 1
        start = pixels.find(rgb, start + 1)
    return count


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class NativeBorrowRevokeTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device, and without one the compositor
        # never owns a framebuffer and never composites.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        cls.tmp = tempfile.mkdtemp(prefix="native-borrow-revoke-")

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _surface_pixels(self, name):
        path = os.path.join(self.tmp, name)
        self.session.monitor.hmp(f"screendump {path}")
        _w, _h, pixels = read_ppm(path)
        return count_rgb(pixels, SURFACE_RGB)

    def _await_surface_pixels(self, name, done):
        """Screendump until done(count) holds or COMPOSITE_S passes; the last
        count. The compositor composites on its own schedule after the marker
        that asked for a frame, so one dump at a fixed delay can catch the
        frame before it."""
        deadline = time.time() + COMPOSITE_S
        while True:
            count = self._surface_pixels(name)
            if done(count) or time.time() >= deadline:
                return count
            # Keep reading the console between dumps.
            self.session._pump(0.25)

    def _expect(self, mark, needle, why):
        self.assertTrue(
            self.session.expect_from(mark, needle, timeout_s=90),
            f"{why}\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_released_surface_leaves_the_compositor(self):
        """After the release, the compositor composites zeros, not the surface."""
        mark = self.session.mark()
        self.session.send("spawn /wasmos/examples/surface_revoke")
        self._expect(mark, b"[surface-revoke] shown", "the window never came up")
        # Regression: #460 -- one dump a fixed 1.5 s after the marker found
        # 960 of the window's pixels under TCG: the compositor had not drawn
        # the window yet, and the precondition failed with nothing wrong.
        shown = self._await_surface_pixels("shown.ppm", lambda n: n >= SHOWN_MIN)
        self.assertGreaterEqual(
            shown,
            SHOWN_MIN,
            f"only {shown} surface pixels on screen before the release, so the "
            "check after it would prove nothing",
        )
        self._expect(
            mark,
            b"[surface-revoke] refocused",
            "the window was not re-composited after the release",
        )
        after = self._await_surface_pixels("after.ppm", lambda n: n <= GONE_MAX)
        self.assertLessEqual(
            after,
            GONE_MAX,
            f"{after} surface pixels still on screen after the surface was "
            "released: the compositor still reads the released buffer's frames",
        )


if __name__ == "__main__":
    unittest.main()
