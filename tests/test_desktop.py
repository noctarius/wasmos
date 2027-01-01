"""The desktop: the compositor's bottom window layer and the workbench's
desktop window on it.

/examples/probes/desktop_layer (examples/c/desktop_layer) opens a BOTTOM window D
and an ordinary window N overlapping it, checks that BOTTOM is refused
together with TOPMOST and with SYSTEM_MODAL and that D can be focused, and
prints where to click. The pointer then clicks the overlap, D alone, and the
overlap again: N hears the first and the last, so neither focusing D nor
clicking it raised it above N; D hears the middle one (GFX_WINDOW_FLAG_BOTTOM,
docs/architecture/20-graphics-framebuffer-and-compositor.md).

The probe ends with N focused. The click that follows, on an empty part of
the workbench's desktop, takes the focus from N's window before the compositor
has reaped it, so a FOCUS_LOST is queued for the ended probe; that event must
not hold up the events of every other window (Regression: #590). The desktop
hears the click and the keys after it: Down selects Computer, Enter opens it in
the explorer. So these tests run in order, a then b then c.

The workbench opens its desktop at start: Computer, User files (the desktop
directory is on the user volume, which ships one), then the entries of
/user/desktop. A folder made in /user/desktop appears and opens the same way.
A document made there opens in the app whose manifest claims its extension:
/examples/apps/launch_probe claims `.lpd` (#527), and is started on it. A
symbolic link to a folder (on a tmpfs over /user/desktop: FAT holds no links)
opens in the explorer like a folder (#629).

The explorer opens a menu at the pointer on a right click on a row (#527,
libui's context menu, ui_menu_popup): its "Open with" lists every app that
claims the document's type, and the one chosen is started on it. explorer -vv
says where each row and each popup of the menu is on screen. Those lines
arrive unprompted, inside whatever command is being typed at the shell, and
carry the "[explorer]" tag that lets a command's echo be found around them.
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

from qemu_test_framework import (
    POINTER_VALUE,
    GuestPointer,
    QemuSession,
    await_desktop_apps,
    default_config,
    requires_package,
)

READY = re.compile(
    rb"\[test\] desktop layer ready overlap (\d+) (\d+) only (\d+) (\d+)"
)
DESKTOP_SIZE = re.compile(rb"\[workbench\] desktop (\d+)x(\d+)")
EXPLORER_STARTED = re.compile(rb"\[workbench\] launch explorer\.wap: [1-9]\d*")
# explorer -vv: a row on screen, and a popup of its context menu once it shows.
NOTE_ROW = re.compile(rb"\[explorer\] row (?i:note\.lpd) at (\d+) (\d+)\r?\n")
NOTE_MENU = re.compile(
    rb"\[explorer\] menu (?i:note\.lpd) at (\d+) (\d+) (\d+) (\d+): Open \| Open with\r?\n"
)
OPEN_WITH_MENU = re.compile(
    rb"\[explorer\] menu Open with at (\d+) (\d+) (\d+) (\d+):[^\r\n]*Launch Probe"
)
# For the regression case of #1090: the lines it waits on before the echo,
# matched with the tag or with the untagged "explorer: " a tree without the fix
# writes, so on such a tree the case fails at the echo and nowhere earlier.
_EXPLORER = rb"(?:\[explorer\] |explorer: )"
ANY_NOTE_ROW = re.compile(_EXPLORER + rb"row (?i:note\.lpd) at (\d+) (\d+)\r?\n")
ANY_DESKTOP_LISTED = re.compile(_EXPLORER + rb"/user/desktop: \d+ items?")
ANY_DESKTOP_READ = re.compile(_EXPLORER + rb"/user/desktop: packages read")
ANY_NOTE_MENU = re.compile(
    _EXPLORER + rb"menu (?i:note\.lpd) at \d+ \d+ \d+ \d+: Open \| Open with\r?\n"
)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/drivers/keyboard.wap", "system/drivers/mouse.wap", on=("x86_64",)
)
@requires_package("system/drivers/virtio_input.wap", on=("aarch64",))
@requires_package(
    "system/services/workbench.wap",
    "system/utils/explorer.wap",
    "/examples/probes/desktop_layer.wap",
    "/examples/probes/open_probe.wap",
    "/examples/apps/launch_probe.wap",
)
class DesktopTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # Windows need the compositor to own a framebuffer: -nographic would
        # remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed(workbench=True)
        # The demo apps take the focus with their first frame; one landing
        # after the desktop was clicked would take the keys meant for it.
        await_desktop_apps(cls.session)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what, timeout_s=60):
        if not self.session.expect_from(start, needle, timeout_s=timeout_s):
            self.fail(f"{what}\n--- tail ---\n{self.session.tail()}\n")

    def monitor(self):
        mon = self.session.monitor
        if mon is None:
            self.skipTest("QMP monitor not connected")
        return mon

    def display(self):
        """The display's size, as the workbench's desktop reports it."""
        self.expect(0, DESKTOP_SIZE, "the workbench never opened its desktop", 120)
        m = DESKTOP_SIZE.search(self.session.buf)
        return int(m.group(1)), int(m.group(2))

    def guest(self):
        """The guest's pointer (GuestPointer): every position is read back
        from the compositor before anything presses there."""
        self.monitor()
        return GuestPointer(self.session)

    def pointer_to(self, x, y):
        self.guest().move_to(x, y)

    def click(self):
        """A left click where the pointer is, and time for the focus it gives
        to land before the keys that follow it."""
        self.guest().press(1)
        time.sleep(0.4)

    def right_click(self):
        """A right click where the pointer is (QEMU's button mask: 2 is the
        right button)."""
        self.guest().press(2)
        time.sleep(0.4)

    def key(self, qcode):
        self.monitor().key_press(qcode)
        time.sleep(0.15)

    def test_a_bottom_window_stays_below(self):
        self.monitor()
        start = self.session.send_command(
            "spawn /examples/probes/desktop_layer", timeout_s=60
        )
        self.expect(
            start, b"[test] desktop layer refuses topmost", "BOTTOM with TOPMOST"
        )
        self.expect(
            start, b"[test] desktop layer refuses modal", "BOTTOM with SYSTEM_MODAL"
        )
        self.expect(start, b"[test] desktop layer focusable", "FOCUS_WINDOW on D")
        self.expect(start, READY, "the probe never placed its windows")
        m = READY.search(self.session.buf[start:])
        overlap = (int(m.group(1)), int(m.group(2)))
        only = (int(m.group(3)), int(m.group(4)))

        mark = self.session.mark()
        self.pointer_to(*overlap)
        self.click()
        self.expect(mark, b"[test] desktop layer click N", "the overlap is N's")

        mark = self.session.mark()
        self.pointer_to(*only)
        self.click()
        self.expect(
            mark, b"[test] desktop layer click D", "D alone did not hear its click"
        )

        mark = self.session.mark()
        self.pointer_to(*overlap)
        self.click()
        self.expect(
            mark,
            b"[test] desktop layer click N",
            "a click on D raised it above N",
        )
        self.expect(start, b"[test] desktop layer done", "the probe did not finish")

    def corner(self):
        """An empty part of the desktop: below and right of every window."""
        width, height = self.display()
        return width - 24, height - 24

    def test_b_input_reaches_the_desktop_after_a_process_ended(self):
        # Regression: #590 -- right after test_a's probe ended with its window
        # focused, the FOCUS_LOST this click queues for it stalled every
        # client's events: the desktop heard neither the click nor the keys.
        corner = self.corner()
        self.expect(
            0,
            b"[workbench] desktop: 2 items",
            "the desktop does not show Computer and User files",
            120,
        )
        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        self.key("down")  # selects the first item, Computer
        self.key("ret")
        self.expect(
            mark, b"[workbench] desktop open Computer", "Enter did not open Computer"
        )
        self.expect(mark, EXPLORER_STARTED, "the explorer did not start for Computer")

    def test_c_a_new_folder_appears_and_opens(self):
        corner = self.corner()
        mark = self.session.mark()
        self.session.send_command("mkdir /user/desktop/Projects", timeout_s=60)
        self.expect(
            mark,
            b"[workbench] desktop: 3 items",
            "a folder made in /user/desktop never appeared",
            60,
        )

        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        for _ in range(3):  # Computer, User files, Projects
            self.key("down")
        self.key("ret")
        # A FAT volume without long names lists the folder in capitals.
        self.expect(
            mark,
            re.compile(rb"\[workbench\] desktop open (?i:projects)\r?\n"),
            "Enter did not open the folder",
        )
        self.expect(mark, EXPLORER_STARTED, "the explorer did not start for the folder")

    def test_d_a_document_opens_in_its_app(self):
        corner = self.corner()
        mark = self.session.mark()
        self.session.send_command(
            "spawn /examples/probes/open_probe write /user/desktop/note.lpd",
            timeout_s=60,
        )
        self.expect(
            mark, b"[test] open_probe wrote /user/desktop/note.lpd", "no document made"
        )
        self.expect(
            mark,
            b"[workbench] desktop: 4 items",
            "the document made in /user/desktop never appeared",
            60,
        )

        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        for _ in range(4):  # Computer, User files, Projects, the document
            self.key("down")
        self.key("ret")
        # A FAT volume without long names lists the file in capitals.
        self.expect(
            mark,
            re.compile(rb"\[workbench\] desktop open (?i:note\.lpd)\r?\n"),
            "Enter did not open the document",
        )
        self.expect(
            mark,
            re.compile(rb"\[test\] launch_probe argv=\[/user/desktop/(?i:note\.lpd)\]"),
            "launch_probe was not started on the document",
        )

    def test_e_a_document_opens_with_an_app_chosen_from_its_menu(self):
        # test_d made /user/desktop/note.lpd; launch_probe claims `.lpd`.
        start = self.session.send_command(
            "spawn explorer -vv /user/desktop", timeout_s=60
        )
        self.expect(
            start, NOTE_ROW, "the explorer never showed the document's row", 120
        )
        self.expect(
            start,
            b"[explorer] /user/desktop: packages read",
            "the listing never settled",
        )
        m = NOTE_ROW.search(self.session.buf, start)
        row = (int(m.group(1)), int(m.group(2)))

        mark = self.session.mark()
        self.pointer_to(*row)
        self.right_click()
        self.expect(mark, NOTE_MENU, "a right click on the row opened no menu")
        m = NOTE_MENU.search(self.session.buf, mark)
        x, y, w, h = (int(v) for v in m.groups())
        row_h = h // 2  # Open, Open with

        # Hovering "Open with" shows the apps; a click on one starts it.
        mark = self.session.mark()
        self.pointer_to(x + w // 2, y + row_h + row_h // 2)
        self.expect(mark, OPEN_WITH_MENU, "Open with did not list launch_probe")
        m = OPEN_WITH_MENU.search(self.session.buf, mark)
        sx, sy, sw, sh = (int(v) for v in m.groups())
        self.pointer_to(x + w - 8, y + row_h + row_h // 2)
        self.pointer_to(sx + sw // 2, sy + row_h // 2)
        self.click()
        self.expect(
            mark,
            re.compile(rb"\[test\] launch_probe argv=\[/user/desktop/(?i:note\.lpd)\]"),
            "launch_probe was not started on the document from the menu",
        )

    def test_e_an_explorer_line_inside_a_typed_command_leaves_it_whole(self):
        """Regression: #1090 -- explorer -v writes its lines unprompted, when the
        frame each reports is presented, to the console the shell echoes on, so
        a line lands inside whatever command is being typed at that moment.
        find_echo steps over whole bracket-tagged lines inside an echo and
        nothing else, and an untagged "explorer: ..." line hid the command
        typed around it: test_e failed with "'cat /sys/gfx/pointer' was never
        echoed" when the listing's status line arrived during a pointer
        read-back. Here the right click that opens the row's menu falls
        between the two halves of a typed command, so the menu's line lands
        inside its echo every time."""
        start = self.session.send_command(
            "spawn explorer -vv /user/desktop", timeout_s=60
        )
        self.expect(
            start, ANY_NOTE_ROW, "the explorer never showed the document's row", 120
        )
        # Every line the listing writes unprompted, so the menu's is the only
        # one still due.
        self.expect(
            start, ANY_DESKTOP_LISTED, "the explorer never reported its listing"
        )
        self.expect(start, ANY_DESKTOP_READ, "the listing never settled")
        m = ANY_NOTE_ROW.search(self.session.buf, start)
        self.pointer_to(int(m.group(1)), int(m.group(2)))

        cmd = "cat /sys/gfx/pointer"
        first, rest = cmd[:9], cmd[9:]  # "cat /sys/", "gfx/pointer"
        mark = self.session.mark()
        self.session.send_keys(first.encode())
        self.expect(
            mark, first.encode(), "the first half of the command was never echoed"
        )
        self.guest().press(2)
        self.expect(mark, ANY_NOTE_MENU, "a right click on the row opened no menu")
        self.session.send_keys(rest.encode() + b"\r\n")
        end = self.session.expect_echo(mark, cmd, timeout_s=60)
        if end is None:
            self.fail(
                f"'{cmd}' was not found around the menu's line\n"
                f"--- tail ---\n{self.session.tail()}\n"
            )
        self.expect(
            end, POINTER_VALUE, f"'{cmd}' typed around the menu's line did not run"
        )
        # A click outside the menu closes it (libui: FOCUS_LOST).
        self.pointer_to(*self.corner())
        self.click()

    @requires_package(
        "system/services/appreg.wap",
        "/examples/apps/reg_unsigned.wap",
        "/examples/apps/reg_altered.wap",
    )
    def test_f_a_package_shows_how_far_it_is_trusted(self):
        """Each package on the desktop is described by the app registry
        (APPREG_IPC_DESCRIBE_REQ, #530): one no trusted key verified carries
        the open padlock, one whose signature does not match its bytes the
        crossed-out one; one whose app name is a verified app's shows under
        its file name, without its icon; and one the registry cannot describe
        is unverified. A FAT volume without long names lists the files in
        capitals. Runs last: the packages add to the desktop's items."""
        mark = self.session.mark()
        for line, made in (
            (
                "spawn /examples/probes/open_probe copy /examples/apps/reg_unsigned.wap "
                "/user/desktop/unsig.wap",
                b"[test] open_probe copied /user/desktop/unsig.wap",
            ),
            (
                "spawn /examples/probes/open_probe copy /examples/apps/reg_altered.wap "
                "/user/desktop/altered.wap",
                b"[test] open_probe copied /user/desktop/altered.wap",
            ),
            (
                "spawn /examples/probes/open_probe write /user/desktop/bogus.wap",
                b"[test] open_probe wrote /user/desktop/bogus.wap",
            ),
        ):
            at = self.session.mark()
            self.session.send_command(line, timeout_s=60)
            self.expect(at, made, f"{line} did not finish")
        for pattern, what in (
            (
                rb"\[workbench\] desktop trust /user/desktop/(?i:unsig\.wap): "
                rb"unsigned renamed withheld\r?\n",
                "the unsigned package claiming a verified app's name",
            ),
            (
                rb"\[workbench\] desktop trust /user/desktop/(?i:altered\.wap): "
                rb"invalid withheld\r?\n",
                "the altered package",
            ),
            (
                rb"\[workbench\] desktop trust /user/desktop/(?i:bogus\.wap): "
                rb"invalid renamed unchecked withheld\r?\n",
                "the file the registry cannot describe",
            ),
        ):
            self.expect(mark, re.compile(pattern), f"{what} was never marked", 120)

        # Another package at the same path, whose manifest reads differently,
        # is described afresh: the registry's listing does not change for it.
        mark = self.session.mark()
        line = (
            "spawn /examples/probes/open_probe copy /examples/apps/reg_altered.wap "
            "/user/desktop/unsig.wap"
        )
        self.session.send_command(line, timeout_s=60)
        self.expect(mark, b"[test] open_probe copied /user/desktop/unsig.wap", line)
        self.expect(
            mark,
            re.compile(
                rb"\[workbench\] desktop trust /user/desktop/(?i:unsig\.wap): "
                rb"invalid withheld\r?\n"
            ),
            "the package that replaced another kept the other's look",
            120,
        )

    @requires_package("system/utils/ln.wap", "system/utils/mount.wap")
    def test_g_a_link_to_a_folder_opens_as_a_folder(self):
        """Regression: #629. A symbolic link on the desktop to a folder is a
        folder: the scan STATs it, following it, and Enter opens it in the
        explorer rather than asking which app opens a file. FAT holds no links,
        so a tmpfs covers /user/desktop. Runs after f: the mount hides what
        the earlier cases put there."""
        for line in ("mkdir -p /tmp/deskwork", "mount -t tmpfs /user/desktop"):
            at = self.session.send_command(line, timeout_s=60)
            self.expect(at, b"wamos> ", f"{line} never ended")
        corner = self.corner()
        mark = self.session.mark()
        at = self.session.send_command(
            "ln -s /tmp/deskwork /user/desktop/work", timeout_s=60
        )
        self.expect(at, b"wamos> ", "ln never ended")
        self.expect(
            mark,
            b"[workbench] desktop: 3 items",
            "the link never appeared beside Computer and User files",
            60,
        )

        mark = self.session.mark()
        self.pointer_to(*corner)
        self.click()
        for _ in range(3):  # Computer, User files, work
            self.key("down")
        self.key("ret")
        self.expect(
            mark,
            re.compile(rb"\[workbench\] desktop open work\r?\n"),
            "Enter did not open it",
        )
        self.expect(
            mark, EXPLORER_STARTED, "the link to a folder did not open in the explorer"
        )


if __name__ == "__main__":
    unittest.main()
