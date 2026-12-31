"""The system file chooser (docs/architecture/20-graphics-framebuffer-and-compositor.md,
"File Chooser").

filechooser is a supervised libui process whose window stays hidden until an
app asks (FILECHOOSER_IPC_OPEN_REQ, a request in a buffer the app owns). The
client here is /wasmos/examples/filechooser_probe (examples/zig/filechooser_probe);
the test answers the dialog by typing into it, after the chooser logs that it
shows the directory -- an event, never a delay.

  bad request   a request whose buffer the app never lent is refused
                FILECHOOSER.BAD_REQUEST without a dialog
  a file        the dialog starts in /wasmos/system/sounds, listing what the
                filters allow; typing a name and Enter chooses it, and the app
                reads the absolute path back from its own buffer
  a folder      in directory mode, typing a folder's name opens it, and Enter
                on an empty field chooses the folder shown
  withdrawn     an app that ends while its dialog shows withdraws it; the
                dialog hides and serves the next request
  a link        a symbolic link to a folder is listed as a folder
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

from qemu_test_framework import QemuSession, default_config, requires_package

PROBE = "/wasmos/examples/filechooser_probe.wap"


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package("system/services/filechooser.wap")
class FileChooserTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device, and without a framebuffer
        # the compositor gives the chooser no window.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        cls._await_log(0, "[filechooser] ready", 90)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()

    @classmethod
    def _await_log(cls, start, text, timeout_s):
        """Wait for a line of the chooser's: on the serial console, or in the
        system log, where a service's lines can land instead."""
        deadline = time.time() + timeout_s
        needle = text.encode()
        while time.time() < deadline:
            if cls.session.expect_from(start, needle, timeout_s=2):
                return
            if text in cls.session.syslog_tail(131072):
                return
        raise AssertionError(
            f"{text!r} never logged.\n--- tail ---\n{cls.session.tail()}\n"
        )

    def _expect(self, start, needle, timeout_s=90):
        ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
        self.assertTrue(
            ok, f"{needle!r} never arrived.\n--- tail ---\n{self.session.tail()}\n"
        )

    def _type(self, text):
        self.session.monitor.type_text(text, delay_s=0.03)

    def _showing(self, start, directory):
        self._await_log(start, f"[filechooser] showing {directory} (", 90)

    def test_a_a_file_is_chosen_by_name(self):
        start = self.session.send_command(f"spawn {PROBE} file")
        self._expect(start, b"[test] filechooser bad request refused")
        self._expect(start, b"[test] filechooser asked")
        self._showing(start, "/wasmos/system/sounds")
        self._type("tone523.ogg\n")
        self._expect(
            start, b"[test] filechooser chose /wasmos/system/sounds/tone523.ogg"
        )
        self._expect(start, b"[test] filechooser done")

    def test_b_a_folder_is_opened_then_chosen(self):
        start = self.session.send_command(f"spawn {PROBE} folder")
        self._expect(start, b"[test] filechooser asked")
        self._showing(start, "/wasmos/system")
        self._type("sounds\n")
        self._showing(start, "/wasmos/system/sounds")
        self._type("\n")
        self._expect(start, b"[test] filechooser chose /wasmos/system/sounds")
        self._expect(start, b"[test] filechooser done")

    def test_c_an_app_that_ends_withdraws_its_dialog(self):
        # A unit, so that `svc kill` can end it while its dialog shows.
        start = self.session.send_command(
            f"svc submit fcprobe {PROBE} restart=never -- withdraw", timeout_s=20
        )
        self._showing(start, "/wasmos")
        self.session.send_command("svc kill fcprobe", timeout_s=20)
        self._await_log(start, "[filechooser] withdrawn", 90)
        # The chooser serves the next request as before.
        start = self.session.send_command(f"spawn {PROBE} file")
        self._showing(start, "/wasmos/system/sounds")
        self._type("tone587.mp3\n")
        self._expect(
            start, b"[test] filechooser chose /wasmos/system/sounds/tone587.mp3"
        )

    @requires_package("system/utils/ln.wap")
    def test_d_a_link_to_a_folder_is_a_folder(self):
        """Regression: #629. A link to a folder is listed as a folder (the
        STAT that follows it decides), one to a file as a file."""
        for line in (
            "mkdir -p /tmp/fclinks/inner",
            "ln -s /wasmos/system /tmp/fclinks/system",
            "ln -s /wasmos/system/sysinit.rc /tmp/fclinks/rc",
        ):
            at = self.session.send_command(line, timeout_s=30)
            self.assertTrue(
                self.session.expect_from(at, b"wamos> ", timeout_s=30),
                f"{line} never ended\n--- tail ---\n{self.session.tail()}\n",
            )
        start = self.session.send_command(f"spawn {PROBE} folder")
        self._showing(start, "/wasmos/system")
        self._type("/tmp/fclinks\n")
        self._showing(start, "/tmp/fclinks")
        shown = re.compile(
            rb"\[filechooser\] showing /tmp/fclinks \((\d+) entries, (\d+) folders\)"
        )
        text = bytes(self.session.buf[start:]) + self.session.syslog_tail(
            131072
        ).encode(errors="replace")
        match = shown.search(text)
        self.assertIsNotNone(
            match, f"no listing line\n--- tail ---\n{self.session.tail()}\n"
        )
        self.assertEqual(
            (int(match.group(1)), int(match.group(2))),
            (3, 2),
            "inner and the link to /wasmos/system are folders, the link to a file is not",
        )
        self._type("\n")
        self._expect(start, b"[test] filechooser chose /tmp/fclinks")


if __name__ == "__main__":
    unittest.main()
