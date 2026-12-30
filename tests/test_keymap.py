"""The keyboard layout is switched at run time and kept across a reboot
(docs/architecture/19-virtual-terminal.md, "Keyboard layouts"; #1232).

The boot uses a copy of the ESP with de-nodeadkeys installed beside the
build's layouts and the shipped /boot/system/keyboard, which names no layout,
so the vt loads the build's default.

- `keymap` prints the active layout, which /sys/tty/keymap names too.
- `keymap list` names every installed layout.
- `keymap set` refuses a layout that is not installed (exit 1, the layout in
  use kept) and an invalid name or a malformed command line (exit 2).
- keymap_noset, the same utility packed without keymap.set
  (examples/c/keymap_fixtures), sends the request and the vt refuses it with
  KEYMAP_NOT_AUTHORIZED -- the utility has no check of its own -- and the
  layout stays.
- `keymap set de-nodeadkeys` switches the vt: /sys/tty/keymap follows, and
  keys typed on the keyboard decode with the German layout -- QEMU's `sendkey`
  names US positions, and `semicolon` `apostrophe` type ö ä.
- `keymap set de-t3` loads de-T3.kmap (FAT looks names up ignoring case) and
  the vt names it as the file does, `de-T3`, in /sys/tty/keymap and the
  utility's message.
- `keymap set de-nodeadkeys --save` writes /boot/system/keyboard; after a
  halt the ESP's file names the layout, and the next boot from that ESP loads
  it.
"""

import os
import re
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

from qemu_test_framework import QemuSession, default_config, requires_package

KEYMAPS = os.path.join(ROOT, "scripts", "system", "keymaps")
GERMAN = "de-nodeadkeys"
# A layout whose file name is mixed-case; FAT finds it in any case.
MIXED = "de-T3"
LOADED = re.compile(rb"\[vt\] keymap loaded: /boot/system/keymaps/([\w-]+)\.kmap")
LOADED_GERMAN = re.compile(
    rb"\[vt\] keymap loaded: /boot/system/keymaps/de-nodeadkeys\.kmap \(\d+ rows\)"
)


@requires_package("system/utils/keymap.wap")
class KeymapTest(unittest.TestCase):
    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-keymap-")
        base = default_config()
        cls.esp = os.path.join(cls.tmpdir, "esp")
        shutil.copytree(base.esp_dir, cls.esp)
        shutil.copyfile(
            os.path.join(KEYMAPS, GERMAN + ".kmap"),
            os.path.join(cls.esp, "system", "keymaps", GERMAN + ".kmap"),
        )
        shutil.copyfile(
            os.path.join(KEYMAPS, MIXED + ".kmap"),
            os.path.join(cls.esp, "system", "keymaps", MIXED + ".kmap"),
        )
        shutil.copyfile(
            os.path.join(SCRIPTS, "system", "keyboard"),
            os.path.join(cls.esp, "system", "keyboard"),
        )
        cls.cfg = replace(base, esp_dir=cls.esp, isolate_esp=False)
        cls.cfg.enable_monitor = True
        cls.session = cls._boot()
        found = cls.session.expect_from(0, LOADED, timeout_s=60)
        cls.default = LOADED.search(bytes(cls.session.buf)).group(1) if found else None

    @classmethod
    def _boot(cls) -> QemuSession:
        session = QemuSession(cls.cfg, timeout_s=300, echo=True)
        session.start()
        session.require_prompt(timeout_s=200)
        return session

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()
        shutil.rmtree(cls.tmpdir, ignore_errors=True)

    def _run(self, command: str) -> bytes:
        start = self.session.send_command(command, timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after {command!r}.\n--- tail ---\n{self.session.tail()}\n",
        )
        return bytes(self.session.buf[start:])

    def _status(self) -> int:
        out = self._run("echo status=${?}.")
        m = re.search(rb"status=(\d+)\.", out)
        self.assertIsNotNone(m, f"no exit status in {out!r}")
        return int(m.group(1))

    def _active(self) -> bytes:
        out = self._run("cat /sys/tty/keymap")
        m = re.search(rb"\n([\w-]+)\r?\n", out)
        self.assertIsNotNone(m, f"/sys/tty/keymap printed nothing: {out!r}")
        return m.group(1)

    def test_0_keymap_names_the_default(self):
        self.assertIsNotNone(self.default, "the vt loaded no layout file at boot")
        self.assertNotEqual(self.default, GERMAN.encode(), "the default is the build's")
        out = self._run("keymap")
        self.assertRegex(out, rb"\n" + re.escape(self.default) + rb"\r?\n")
        self.assertEqual(self._status(), 0)
        self.assertEqual(self._active(), self.default)

    def test_1_keymap_list_names_the_installed_layouts(self):
        out = self._run("keymap list")
        self.assertEqual(self._status(), 0)
        names = set(re.findall(rb"^([\w-]+)\r?$", out, re.M))
        self.assertIn(GERMAN.encode(), names, out)
        self.assertIn(self.default, names, out)
        self.assertNotIn(b"COPYING", out, "a file that is no layout is not listed")

    def test_2_keymap_set_refuses(self):
        out = self._run("keymap set nosuchlayout")
        self.assertIn(b"not installed", out)
        self.assertIn(b"KEYMAP_NOT_INSTALLED", out)
        self.assertEqual(self._status(), 1)
        self.assertEqual(self._active(), self.default, "the layout in use is kept")
        out = self._run("keymap set ../keymaps/us")
        self.assertIn(b"is not a layout name", out)
        self.assertEqual(self._status(), 2)
        self._run("keymap set")
        self.assertEqual(self._status(), 2)
        self._run("keymap set us --keep")
        self.assertEqual(self._status(), 2)

    def test_2a_the_vt_refuses_a_sender_without_keymap_set(self):
        out = self._run("keymap_noset set " + GERMAN)
        self.assertIn(b"the vt refused it", out)
        self.assertIn(b"vt.KEYMAP_NOT_AUTHORIZED", out)
        self.assertEqual(self._status(), 1)
        self.assertEqual(self._active(), self.default, "the layout in use is kept")

    def test_2b_a_name_in_another_case_is_spelled_as_its_file(self):
        out = self._run("keymap set " + MIXED.lower())
        self.assertRegex(out, rb"keymap: de-T3 \(\d+ keys\)")
        self.assertEqual(self._status(), 0)
        self.assertEqual(self._active(), MIXED.encode())

    def test_3_keymap_set_switches_the_typed_keys(self):
        out = self._run("keymap set " + GERMAN)
        self.assertRegex(out, rb"keymap: de-nodeadkeys \(\d+ keys\)")
        self.assertEqual(self._status(), 0)
        self.assertEqual(self._active(), GERMAN.encode())
        out = self._run("keymap")
        self.assertRegex(out, rb"\nde-nodeadkeys\r?\n")

        mon = self.session.monitor
        self.assertIsNotNone(mon, "QMP monitor not connected")
        # F2 shows tty1, the slot bound to serial, so its echo comes back here.
        mon.key_press("f2")
        self.session._pump(0.5)
        mark = self.session.mark()
        for key in ("e", "c", "h", "o", "spc", "semicolon", "apostrophe", "ret"):
            mon.hmp(f"sendkey {key}")
            self.session._pump(0.1)
        printed = re.compile(rb"\n" + re.escape("öä".encode()) + rb"\r?\n")
        self.assertTrue(
            self.session.expect_from(mark, printed, timeout_s=30),
            f"the keys did not type ö ä\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_4_a_saved_layout_is_loaded_at_the_next_boot(self):
        out = self._run("keymap set " + GERMAN + " --save")
        self.assertIn(b"saved to /boot/system/keyboard", out)
        self.assertEqual(self._status(), 0)
        out = self._run("cat /boot/system/keyboard")
        self.assertIn(b"layout de-nodeadkeys", out)

        session = self.session
        type(self).session = None
        why = session.halt()
        session.close()
        self.assertIsNone(why, why)
        with open(os.path.join(self.esp, "system", "keyboard"), "rb") as f:
            saved = f.read()
        self.assertRegex(saved, rb"(?m)^layout de-nodeadkeys$")

        type(self).session = self._boot()
        self.assertTrue(
            self.session.expect_from(0, LOADED_GERMAN, timeout_s=60),
            f"the saved layout was not loaded\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertEqual(self._active(), GERMAN.encode())


if __name__ == "__main__":
    unittest.main()
