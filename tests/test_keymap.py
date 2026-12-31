"""The keyboard layout is switched at run time and kept across a reboot
(docs/architecture/19-virtual-terminal.md, "Keyboard layouts"; #1232).

The boot uses a private system image (prepare_system_image) with
de-nodeadkeys, us and de-T3 installed beside the build's layouts and the
shipped /wasmos/etc/keyboard, which names no layout, so the vt loads the
build's default. The image is attached without a snapshot, so what the guest
saves on /wasmos reaches the next boot. The layout switched to is
de-nodeadkeys, or us on a build whose default is de-nodeadkeys.

- `keymap` prints the active layout, which /sys/tty/keymap names too.
- `keymap list` names every installed layout.
- `keymap set` refuses a layout that is not installed (exit 1, the layout in
  use kept) and an invalid name or a malformed command line (exit 2).
- keymap_noset, the same utility packed without keymap.set
  (examples/c/keymap_fixtures), sends the request and the vt refuses it with
  KEYMAP_NOT_AUTHORIZED -- the utility has no check of its own -- and the
  layout stays.
- `keymap set <target>` switches the vt: /sys/tty/keymap follows, and keys
  typed on the keyboard decode with that layout -- QEMU's `sendkey` names US
  positions, and `semicolon` `apostrophe` `y` type ö ä z in de-nodeadkeys,
  `y` `z` type y z in us.
- `keymap set de-T3` loads de-T3.kmap and the vt names it as the file does,
  `de-T3`, in /sys/tty/keymap and the utility's message; the system volume
  (WFS) looks names up by their exact bytes, so `keymap set de-t3` finds no
  layout and is refused.
- `keymap set <target> --save` writes /wasmos/etc/keyboard, on the system
  volume (doc 42, #1239), which reads back with the layout; after a halt the
  next boot from that image loads it, and its file still names it.
"""

import os
import re
import shutil
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    default_config,
    prepare_system_image,
    requires_package,
)

KEYMAPS = os.path.join(ROOT, "scripts", "system", "keymaps")
GERMAN = "de-nodeadkeys"
US = "us"
# The keys `sendkey` presses (US positions) after "echo " in each layout a
# test switches to, and what they type there: ö ä z in de-nodeadkeys (QWERTZ),
# y z in us. Characters the shell would read as syntax are avoided.
TYPED = {
    GERMAN: (("semicolon", "apostrophe", "y"), "öäz"),
    US: (("y", "z"), "yz"),
}
# A layout whose file name is mixed-case; WFS finds it in that case only.
MIXED = "de-T3"
LOADED = re.compile(rb"\[vt\] keymap loaded: /wasmos/system/keymaps/([\w-]+)\.kmap")


@requires_package("system/utils/keymap.wap")
class KeymapTest(unittest.TestCase):
    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cls.tmpdir = tempfile.mkdtemp(prefix="wasmos-keymap-")

        def install_layouts(tree):
            for layout in (GERMAN, US, MIXED):
                shutil.copyfile(
                    os.path.join(KEYMAPS, layout + ".kmap"),
                    os.path.join(tree, "system", "keymaps", layout + ".kmap"),
                )
            shutil.copyfile(
                os.path.join(SCRIPTS, "system", "keyboard"),
                os.path.join(tree, "etc", "keyboard"),
            )

        cls.cfg = default_config()
        # Both boots attach this image without a snapshot: the second one reads
        # what the first saved.
        cls.cfg.system_image = prepare_system_image(
            cls.cfg, cls.tmpdir, install_layouts
        )
        cls.cfg.system_snapshot = False
        cls.cfg.enable_monitor = True
        cls.session = cls._boot()
        found = cls.session.expect_from(0, LOADED, timeout_s=60)
        cls.default = LOADED.search(bytes(cls.session.buf)).group(1) if found else None
        # A switch must change the layout, so a build defaulting to the German
        # layout switches to us instead.
        cls.target = US if cls.default == GERMAN.encode() else GERMAN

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
        self.assertNotEqual(self.default, self.target.encode())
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
        out = self._run("keymap_noset set " + self.target)
        self.assertIn(b"the vt refused it", out)
        self.assertIn(b"vt.KEYMAP_NOT_AUTHORIZED", out)
        self.assertEqual(self._status(), 1)
        self.assertEqual(self._active(), self.default, "the layout in use is kept")

    def test_2b_a_mixed_case_name_is_spelled_as_its_file(self):
        out = self._run("keymap set " + MIXED.lower())
        self.assertIn(b"KEYMAP_NOT_INSTALLED", out, "WFS names are case-sensitive")
        self.assertEqual(self._status(), 1)
        out = self._run("keymap set " + MIXED)
        self.assertRegex(out, rb"keymap: de-T3 \(\d+ keys\)")
        self.assertEqual(self._status(), 0)
        self.assertEqual(self._active(), MIXED.encode())

    def test_3_keymap_set_switches_the_typed_keys(self):
        target = self.target.encode()
        out = self._run("keymap set " + self.target)
        self.assertRegex(out, rb"keymap: " + re.escape(target) + rb" \(\d+ keys\)")
        self.assertEqual(self._status(), 0)
        self.assertEqual(self._active(), target)
        out = self._run("keymap")
        self.assertRegex(out, rb"\n" + re.escape(target) + rb"\r?\n")

        mon = self.session.monitor
        self.assertIsNotNone(mon, "QMP monitor not connected")
        # F2 shows tty1, the slot bound to serial, so its echo comes back here.
        mon.key_press("f2")
        self.session._pump(0.5)
        mark = self.session.mark()
        keys, typed = TYPED[self.target]
        for key in ("e", "c", "h", "o", "spc", *keys, "ret"):
            mon.hmp(f"sendkey {key}")
            self.session._pump(0.1)
        printed = re.compile(rb"\n" + re.escape(typed.encode()) + rb"\r?\n")
        self.assertTrue(
            self.session.expect_from(mark, printed, timeout_s=30),
            f"the keys did not type {typed}\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_4_a_saved_layout_is_loaded_at_the_next_boot(self):
        target = self.target.encode()
        out = self._run("keymap set " + self.target + " --save")
        self.assertIn(b"saved to /wasmos/etc/keyboard", out)
        self.assertEqual(self._status(), 0)
        out = self._run("cat /wasmos/etc/keyboard")
        self.assertRegex(out, rb"(?m)^layout " + re.escape(target) + rb"\r?$")

        session = self.session
        type(self).session = None
        why = session.halt()
        session.close()
        self.assertIsNone(why, why)

        type(self).session = self._boot()
        self.assertTrue(
            self.session.expect_from(
                0,
                re.compile(
                    rb"\[vt\] keymap loaded: /wasmos/system/keymaps/"
                    + re.escape(target)
                    + rb"\.kmap \(\d+ rows\)"
                ),
                timeout_s=60,
            ),
            f"the saved layout was not loaded\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertEqual(self._active(), target)
        out = self._run("cat /wasmos/etc/keyboard")
        self.assertRegex(
            out,
            rb"(?m)^layout " + re.escape(target) + rb"\r?$",
            "the saved file did not reach the system volume",
        )


if __name__ == "__main__":
    unittest.main()
