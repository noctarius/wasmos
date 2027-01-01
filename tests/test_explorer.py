"""The graphical file explorer reads the VFS through fs-manager's client protocol.

explorer is a libui window, so what it shows is not on any serial line. Started
with -v it also writes its status line to its console as
"[explorer] <path>: <status>" once the frame showing it has been presented, and
that is the observable channel here: a listing reports "<n> item(s)", a failure
reports what failed.

Regression: 2026-12-05-explorer-chdir-without-buffer -- fs-manager's CHDIR
carries its target in a client-owned transfer buffer and answers the resolved
working directory back into it, so a CHDIR that names no buffer is refused.
explorer still sent its "go to the root" CHDIR with no buffer (arg2 = arg3 = 0),
every startup failed with "FS unavailable", and the window never listed
anything.

Why this test needs a DISPLAY: explorer opens a compositor window before it
touches the filesystem, and without a framebuffer the compositor has no window
to give it. `display = "none"` keeps the display device without opening a host
window.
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

from qemu_test_framework import (
    QemuSession,
    default_config,
    requires_package,
    switched_off_packages,
)

# A successful listing of the root, as explorer -v reports it.
ROOT_LISTED = re.compile(rb"\[explorer\] /: \d+ items?")
# A successful listing of /boot, under the canonical path fs-manager resolved.
BOOT_LISTED = re.compile(rb"\[explorer\] /boot: \d+ items?")
# A listing of a four-level directory.
LICENSES_LISTED = re.compile(rb"\[explorer\] /wasmos/system/fonts/licenses: \d+ items?")
# A listing of /examples/probes, the largest directory a default boot has.
EXAMPLES_LISTED = re.compile(rb"\[explorer\] /examples/probes: \d+ items?")
# A listing of /examples/apps, where launch_probe and the registry fixtures are.
APPS_LISTED = re.compile(rb"\[explorer\] /examples/apps: \d+ items?")
# What explorer reported when its first CHDIR was refused.
FS_UNAVAILABLE = b"FS unavailable"
# The font service's report that a glyph was left blank because its raster
# arena was full (kernel log).
ARENA_EXHAUSTED = "[font] raster arena exhausted"


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class ExplorerTest(unittest.TestCase):
    """explorer lists the VFS it is started in."""

    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and explorer never gets a window.
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        cls.session.require_boot_mount(timeout_s=120)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_lists_the_root_at_startup(self):
        """explorer starts at the VFS root and lists it."""
        start = self.session.send_command("spawn explorer -v")
        listed = self.session.expect_from(start, ROOT_LISTED, timeout_s=60)
        output = bytes(self.session.buf[start:])
        self.assertNotIn(
            FS_UNAVAILABLE,
            output,
            f"explorer could not change to the root directory\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_opens_the_directory_it_is_started_in(self):
        """A start directory reaches fs-manager as a CHDIR with a path, and the
        window shows the path fs-manager resolved it to: a trailing slash and a
        doubled one are gone."""
        start = self.session.send_command("spawn explorer -v //boot/")
        listed = self.session.expect_from(start, BOOT_LISTED, timeout_s=60)
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /boot\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_resolves_a_relative_start_directory(self):
        """A start directory without a leading slash is resolved against the
        working directory explorer inherits from the shell (the root here)."""
        start = self.session.send_command("spawn explorer -v boot")
        listed = self.session.expect_from(start, BOOT_LISTED, timeout_s=60)
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /boot for a relative start "
            f"directory\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_large_directory_does_not_lose_the_window_text(self):
        """Regression: 2026-12-06-font-reply-dropped-on-full-queue -- the font
        service answered a request with one send and ignored its result. A
        READDIR of a large directory arrives as hundreds of 4-byte stream
        frames that fill the window's 32-message endpoint; a font answer sent
        while it was full was dropped, libui's text pipeline waited for it
        forever, and the window never drew a single label (about half the
        time for /examples/probes). -v reports the status only once a frame showing
        it is on screen with all its text, so each report is the evidence.
        Several windows are opened because one survives the race by luck.

        Regression: #406 -- the listing itself was streamed four bytes per
        message, and fs-manager, retrying the client's full endpoint with
        yields that seldom ran the lower-priority app, gave up and dropped the
        rest of it: the window never reported its listing (every run on a
        local single-CPU WARP boot). A listing is now one reply per chunk of a
        buffer the client lends."""
        for attempt in range(3):
            start = self.session.send_command("spawn explorer -v /examples/probes")
            listed = self.session.expect_from(start, EXAMPLES_LISTED, timeout_s=60)
            self.assertTrue(
                listed,
                f"explorer window {attempt + 1} never showed its listing of "
                f"/examples/probes with its text\n--- tail ---\n{self.session.tail()}\n",
            )

    @requires_package("/examples/apps/launch_probe.wap")
    def test_a_package_shows_its_display_name_icon_and_trust(self):
        """A `.wap` row shows the package's own icon and its manifest's
        display_name (#527): launch_probe's manifest names it "Launch Probe"
        with a TinyVG icon, which the explorer reads from the package's asset
        table and registers with its window. -vv reports each package row it
        relabels, then that every package has been read; the test waits for
        that, so this window prints nothing while later tests type."""
        start = self.session.send_command("spawn explorer -vv /examples/apps")
        self.assertTrue(
            self.session.expect_from(start, APPS_LISTED, timeout_s=60),
            f"explorer never listed /examples/apps\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            self.session.expect_from(
                start, b"[explorer] /examples/apps: packages read", timeout_s=120
            ),
            f"explorer never finished reading the packages of /examples/apps\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        # With an app registry each package row is described too
        # (APPREG_IPC_DESCRIBE_REQ, #530): one no trusted key verified carries
        # a padlock and says so in its Kind, and one whose app name is a
        # verified app's shows under its file name, without its icon. -vv
        # reports each marked row and that every package has been described;
        # this window is quiet only once that has ended. Console lines may
        # arrive late, so each is waited for.
        registry = (
            "system/services/appreg.wap",
            "/examples/apps/reg_unsigned.wap",
            "/examples/apps/reg_altered.wap",
        )
        if not set(registry) & switched_off_packages():
            self.assertTrue(
                self.session.expect_from(
                    start,
                    b"[explorer] /examples/apps: packages described",
                    timeout_s=240,
                ),
                f"explorer never had the packages of /examples/apps described\n"
                f"--- tail ---\n{self.session.tail()}\n",
            )
            for line in (
                b"[explorer] trust /examples/apps/reg_unsigned.wap: unsigned renamed withheld\r",
                b"[explorer] trust /examples/apps/reg_altered.wap: invalid withheld\r",
            ):
                self.assertTrue(
                    self.session.expect_from(start, line, timeout_s=30),
                    f"{line!r} never came\n--- tail ---\n{self.session.tail()}\n",
                )
            self.assertNotIn(
                b"[explorer] trust /examples/apps/launch_probe.wap",
                bytes(self.session.buf[start:]),
                "a verified package was marked",
            )
        self.assertIn(
            b"[explorer] package /examples/apps/launch_probe.wap: Launch Probe (icon)",
            bytes(self.session.buf[start:]),
            f"launch_probe's row never showed its name and icon\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_deep_directory_does_not_overflow_the_stack(self):
        """Regression: 2026-12-06-explorer-tree-walk-stack-overflow -- explorer
        ran on the toolchain's default 4 KiB shadow stack, and its folder-tree
        walk recursed once per path component with two 256-byte path buffers
        in every frame, below a handler chain full of path-sized buffers. Four
        levels deep the stack ran past the bottom of linear memory and wrapped
        to an address near 4 GiB, which WARP reports as "Could not extend
        linear memory": explorer died on opening any four-level directory
        (/wasmos/system/fonts/licenses, /wasmos/system/net/certificates). explorer
        reports a listing only once its folder tree is rebuilt, so the report is
        evidence the recursive walk ran and survived."""
        start = self.session.send_command(
            "spawn explorer -v /wasmos/system/fonts/licenses"
        )
        listed = self.session.expect_from(start, LICENSES_LISTED, timeout_s=60)
        output = bytes(self.session.buf[start:])
        self.assertNotIn(
            b"Could not extend linear memory",
            output,
            f"explorer trapped opening a four-level directory\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /wasmos/system/fonts/licenses\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_a_long_status_line_is_drawn_whole(self):
        """Regression: 2026-12-05-font-arena-per-string -- the font service
        reset its stb_truetype bump arena once per string, while every glyph's
        rasterisation allocates from it, so the arena filled after about two
        dozen glyphs and the rest of the string came out blank: every libui
        label and window title longer than that was cut off mid-word. A root
        listing's status ("<n> items (<n> folders, <n> files)") is longer than
        that, so drawing it is the trigger, and the listing report -- printed
        only after the frame showing it was presented -- is the evidence that
        it was drawn."""
        start = self.session.send_command("spawn explorer -v")
        listed = self.session.expect_from(start, ROOT_LISTED, timeout_s=60)
        self.assertTrue(
            listed,
            f"explorer never reported a listing of /, so no long status was "
            f"drawn and nothing below is tested\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertFalse(
            ARENA_EXHAUSTED in self.session.syslog_tail(1 << 20),
            "the font service dropped glyphs of a string because its raster "
            "arena was full",
        )


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class ExplorerTrustTest(unittest.TestCase):
    """explorer marks a package the app registry cannot describe. A boot of
    its own: every ExplorerTest window stays open, and a boot holds only so
    many WARP linear-memory slots."""

    session: QemuSession

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.nographic = False
        cfg.display = "none"
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    @requires_package("system/services/appreg.wap", "system/utils/ln.wap")
    def test_a_package_the_registry_cannot_describe_is_unverified(self):
        """A `.wap` row whose DESCRIBE the registry answers with an error --
        here NOT_A_PACKAGE, for a link to a text file -- shows as unverified,
        under its file name and with its kind's icon: a package can make its
        answer fail (a display_name too long for the answer's room), so an
        error never leaves a row looking verified."""
        for line in (
            "mkdir -p /tmp/failclosed",
            "ln -s /wasmos/system/sysinit.rc /tmp/failclosed/bogus.wap",
        ):
            at = self.session.send_command(line)
            self.assertTrue(
                self.session.expect_from(at, b"wamos> ", timeout_s=30),
                f"{line} never ended\n--- tail ---\n{self.session.tail()}\n",
            )
        start = self.session.send_command("spawn explorer -vv /tmp/failclosed")
        line = b"[explorer] trust /tmp/failclosed/bogus.wap: invalid renamed unchecked withheld\r"
        self.assertTrue(
            self.session.expect_from(start, line, timeout_s=60),
            f"{line!r} never came\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            self.session.expect_from(
                start, b"[explorer] /tmp/failclosed: packages described", timeout_s=30
            ),
            f"--- tail ---\n{self.session.tail()}\n",
        )

    @requires_package("system/utils/ln.wap")
    def test_a_link_shows_as_what_it_leads_to(self):
        """Regression: #629. A link to a folder sorts with the folders, ahead
        of a real folder after it in name order; a link to a file stays among
        the files. -vv reports where each row is on screen."""
        for line in (
            "mkdir -p /tmp/linkview/zfolder",
            "ln -s /wasmos/system /tmp/linkview/alink",
            "ln -s /wasmos/system/sysinit.rc /tmp/linkview/brc",
        ):
            at = self.session.send_command(line)
            self.assertTrue(
                self.session.expect_from(at, b"wamos> ", timeout_s=30),
                f"{line} never ended\n--- tail ---\n{self.session.tail()}\n",
            )
        start = self.session.send_command("spawn explorer -vv /tmp/linkview")
        rows = {}
        for name in (b"alink", b"zfolder", b"brc"):
            pattern = re.compile(
                rb"\[explorer\] row " + name + rb" at (\d+) (\d+)\r?\n"
            )
            self.assertTrue(
                self.session.expect_from(start, pattern, timeout_s=60),
                f"row {name!r} never showed\n--- tail ---\n{self.session.tail()}\n",
            )
            match = pattern.search(bytes(self.session.buf[start:]))
            rows[name] = int(match.group(2))
        # The status line counts the link to a folder, the folder and the link
        # to a file. -v prints it once a frame showing it is presented, in
        # either order with the rows; -vv ends the row report with "packages
        # read", a write of its own after the last row.
        for tail_line in (
            b"[explorer] /tmp/linkview: 3 items",
            b"[explorer] /tmp/linkview: packages read",
        ):
            self.assertTrue(
                self.session.expect_from(start, tail_line, timeout_s=60),
                f"{tail_line!r} never came\n--- tail ---\n{self.session.tail()}\n",
            )
        self.assertLess(
            rows[b"alink"],
            rows[b"zfolder"],
            "the link to a folder is listed as a folder",
        )
        self.assertLess(
            rows[b"zfolder"], rows[b"brc"], "the link to a file is listed as a file"
        )


if __name__ == "__main__":
    unittest.main()
