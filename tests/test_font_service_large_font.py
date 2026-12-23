"""The font service loads a font file of any size.

Regression: 2026-12-05-font-service-256k-cap -- the font service read each font
with one FS_IPC_READ_PATH into a single transfer buffer and refused any file
larger than 256 KiB ("[font] file too large"), a size it named after a process
manager buffer that had long since grown. A hinted Roboto Serif instance is
~270 KB, so a stock upstream face could not be installed, and the face simply
stayed unavailable to every client.

The boot here installs a 3.9 MB TrueType file as roboto_serif.ttf: the upstream
Roboto Serif variable font from the build's font cache (every build fetches it
to generate roboto_serif.ttf), which stb_truetype reads as its default
instance. Every built-in face must load.
"""

import os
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

from qemu_test_framework import QemuSession, default_config, requires_build_output

# The upstream file scripts/fetch_fonts.py caches while building the fonts.
LARGE_FONT = os.path.join(
    ROOT, ".cache", "fonts", "RobotoSerif[GRAD,opsz,wdth,wght].ttf"
)
# The faces the font service loads (font_service.zig, BUILTIN_FONTS).
BUILTIN_FACES = 4


@requires_build_output(LARGE_FONT, reason="the build's font cache is not present")
class FontServiceLargeFontTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Cleanups are registered as soon as each resource exists, so a boot
        # that fails in setUpClass still removes the ESP copy and stops QEMU
        # (tearDownClass does not run then).
        root = tempfile.mkdtemp(prefix="wasmos-bigfont-")
        cls.addClassCleanup(shutil.rmtree, root, ignore_errors=True)
        esp = os.path.join(root, "esp")
        shutil.copytree(default_config().esp_dir, esp)
        shutil.copyfile(
            LARGE_FONT, os.path.join(esp, "system", "fonts", "roboto_serif.ttf")
        )
        cls.size = os.path.getsize(LARGE_FONT)
        cls.session = QemuSession(
            replace(default_config(), esp_dir=esp, isolate_esp=False),
            timeout_s=180,
            echo=True,
        )
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt(timeout_s=150)
        cls.log = cls.session.syslog_wait_count("[font] service ready", 1, timeout_s=30)

    @classmethod
    def _stop_session(cls):
        try:
            cls.session.send("halt")
        except RuntimeError:
            pass  # the guest is already gone, or never came up
        cls.session.close()

    def test_a_font_larger_than_one_transfer_chunk_loads(self):
        self.assertGreater(self.size, 1 << 20, "the staged font is not large")
        self.assertTrue(self.log, "the font service never reported ready")
        self.assertFalse(
            "[font] file too large" in self.log,
            "the font service refused the file for its size",
        )
        self.assertEqual(
            self.log.count("[font] loaded ok"),
            BUILTIN_FACES,
            f"not every built-in face loaded with a {self.size}-byte roboto_serif.ttf\n"
            f"--- font log ---\n"
            + "\n".join(line for line in self.log.splitlines() if "[font]" in line),
        )


if __name__ == "__main__":
    unittest.main()
