"""Resizing the terminal window again and again leaves the system running, and
closing it ends the session.

Each resize hands libui a surface of the new size: it maps a fresh transfer
buffer into the terminal's linear memory as a window and unmaps the old one.
The test drags the window's resize handle with the monitor's mouse, the way a
user does: press on the handle, drag, release, a number of times, shrinking
and growing the window by turns.

The shell's grid follows the window: the terminal lays its slot out to the
cells the canvas holds after each resize and logs the geometry the vt
accepted ("[terminal] grid <cols>x<rows>"). The last shrink must leave a grid
with fewer columns and rows than before it.

Locating the handle: the focused window's border is the only place the
compositor paints in FOCUS_BORDER, so the bounding box of that colour in a
screendump is the terminal's outer rectangle (the newest window has focus).
The handle is the 12-pixel square in its lower right corner.

Reaching the handle: the monitor's moves and clicks are relative events, and
the guest is not guaranteed to see each one -- QEMU drops a batch of input
events when the virtio-input event queue has no free buffer, which a slow
guest under load reaches. A lost move puts the pointer beside the handle; a
lost press leaves the window behind while the pointer moves on, and the next
press lands on the desktop, which takes focus from every window. So no drag
trusts the previous one: each reads the window's outline, finds the pointer
in a screendump (the compositor draws it into the framebuffer) and corrects
until it sits on the handle, drags, and checks that the outline changed,
dragging again if it did not.

The VACUITY GUARD is the window's outline after a final shrink: if the drags
never reached the handle, the window keeps its size, and the absence of the
failure would prove nothing.

Regression: #418 -- a window was placed above linear memory's formal size and
unmapping it never gave that range back, so every resize placed the next
surface higher. After a handful of drags the reservation ran out: the log
flooded with "[warp] xfer unmap: slot page re-commit failed" and "Could not
extend linear memory", and the churn took down the critical fs-tmpfs unit,
which halted the whole system.

Closing: a click on the close button in the title bar's right end asks the
terminal to close (GFX_EVENT_CLOSE_REQUEST). The terminal logs it ("[terminal]
window closed: run 0, close requested"), closes its slot and ends. The vt
frees the slot and hangs up its reader, which is the only thing that ends the
shell, so the shell leaving `ps` shows the slot was closed (doc 19, "Close").
A process the shell started outlives the session.

Why this test needs a DISPLAY: the terminal opens a compositor window, and
without a framebuffer the compositor has none to give it. `display = "none"`
keeps the display device without opening a host window.
"""

import os
import re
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
    await_desktop_apps,
    default_config,
    flaky,
    requires_driver,
)

SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)\r?\n")
GRID = re.compile(rb"\[terminal\] grid (\d+)x(\d+)")
# The grid the terminal opens with, until it logs another.
OPENING_GRID = (80, 24)
# gfx_compositor's border colour for the focused window.
FOCUS_BORDER = bytes((0x7E, 0xC8, 0xFF))
# gfx_compositor CHROME_RESIZE_HANDLE_SZ is 12; aim at its middle.
HANDLE_INSET = 6
ROUNDS = 16
DRAG_X = 160
DRAG_Y = 80
MOUSE_STEP = 16
# Screendump-and-correct rounds allowed for bringing the pointer to the handle.
AIM_ROUNDS = 8
# Drags allowed for one resize whose input the guest may have dropped.
DRAG_ATTEMPTS = 3
CLOSE_REQUESTED = re.compile(
    rb"\[terminal\] window closed: run 0, close requested\r?\n"
)
# gfx_compositor window_close_rect: a 14-pixel square 3 pixels inside the
# outer right edge, centred in the 24-pixel title bar; aim at its middle.
CLOSE_FROM_RIGHT = 9
CLOSE_FROM_TOP = 12
# The terminal's root panel pads the grid by ROOT_PAD (8) pixels inside the
# 1-pixel window border; aim at the middle of the left margin.
MARGIN_FROM_LEFT = 5
# Distance from the screen's edges of the desktop spot that takes window
# focus away.
DESKTOP_INSET = 20
# Where a failure leaves its screendump (CI uploads it); unset keeps none.
EVIDENCE = os.environ.get("WASMOS_TEST_EVIDENCE", "")
# gfx_compositor draw_cursor_overlay: a triangle with its tip at the pointer,
# black on its left column and diagonal, white inside. Rows 2..8 below the tip
# read black, (row - 1) white, black.
BLACK = b"\x00\x00\x00"
WHITE = b"\xff\xff\xff"
CURSOR_ROWS = tuple(BLACK + WHITE * (k - 1) + BLACK for k in range(2, 9))

FAILURES = (
    b"slot page re-commit failed",
    b"Could not extend linear memory",
    b"KERNEL PANIC",
    b"died (trapped",
    b"[pm] shutdown: begin",
)


def ps_row(pid: int, name: str) -> "re.Pattern[bytes]":
    """A `ps` table row for `pid` named `name`: the pid first, the name last."""
    return re.compile(rb"(?m)^\s*%d\s+\d+\s.*\s%s\r?$" % (pid, name.encode()))


def ps_child(ppid: int, name: str) -> "re.Pattern[bytes]":
    """A `ps` table row for a process named `name` whose parent is `ppid`."""
    return re.compile(rb"(?m)^\s*\d+\s+%d\s.*\s%s\r?$" % (ppid, name.encode()))


def ps_named(name: str) -> "re.Pattern[bytes]":
    """A `ps` table row for any process named `name`."""
    return re.compile(rb"(?m)^\s*\d+\s+\d+\s.*\s%s\r?$" % name.encode())


def sendkey_names(text: str) -> list:
    """The monitor's sendkey names that type `text` (lower case, space, '_'
    and newline)."""
    special = {" ": "spc", "\n": "ret", "_": "shift-minus"}
    return [special.get(ch, ch) for ch in text]


def read_ppm(path: str):
    """(width, height, rgb bytes) of a binary PPM screendump."""
    with open(path, "rb") as f:
        data = f.read()
    magic, dims, _maxval, pixels = data.split(b"\n", 3)
    if magic != b"P6":
        raise ValueError(f"not a binary PPM: {magic!r}")
    width, height = map(int, dims.split())
    return width, height, pixels


def focused_window(width: int, height: int, pixels: bytes):
    """(left, top, right, bottom) of the FOCUS_BORDER pixels, or None."""
    left = top = None
    right = bottom = -1
    stride = width * 3
    for y in range(height):
        row = pixels[y * stride : (y + 1) * stride]
        x = row.find(FOCUS_BORDER)
        while x != -1 and x % 3:
            x = row.find(FOCUS_BORDER, x + 1)
        if x == -1:
            continue
        last = row.rfind(FOCUS_BORDER)
        while last % 3:
            last = row.rfind(FOCUS_BORDER, 0, last)
        left = x // 3 if left is None else min(left, x // 3)
        right = max(right, last // 3)
        top = y if top is None else top
        bottom = y
    if left is None:
        return None
    return left, top, right, bottom


def find_cursor(width: int, height: int, pixels: bytes):
    """(x, y) of the pointer's tip, or None when no cursor is drawn.

    TODO(#423): ask the compositor for the pointer position instead; this
    depends on draw_cursor_overlay's shape and colours."""
    stride = width * 3
    first = CURSOR_ROWS[0]
    for y in range(2, height - len(CURSOR_ROWS)):
        row = pixels[y * stride : (y + 1) * stride]
        at = row.find(first)
        while at != -1:
            if at % 3 == 0:
                x = at // 3
                tip = (y - 2) * stride + at
                if pixels[tip : tip + 3] == BLACK and all(
                    pixels[(y + i) * stride + at :].startswith(CURSOR_ROWS[i])
                    for i in range(1, len(CURSOR_ROWS))
                ):
                    return x, y - 2
            at = row.find(first, at + 1)
    return None


@requires_driver("WASMOS_DRV_VIRTIO_GPU", on=("aarch64",))
class TerminalResizeTest(unittest.TestCase):
    """Dragging the terminal's resize handle many times breaks nothing."""

    session: QemuSession
    shell_pid: int = 0
    mark: int = 0
    # One line per drag: what the test saw before it, where the pointer was,
    # and what it saw after.
    trace: list

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and the terminal never gets a window.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        # A demo window presenting after the terminal's would take its focus.
        await_desktop_apps(cls.session)
        start = cls.session.send_command("spawn terminal")
        if cls.session.expect_from(start, SESSION, timeout_s=90):
            match = SESSION.search(bytes(cls.session.buf[start:]))
            cls.shell_pid = int(match.group(2))
        # The first frame is drawn after the session line; give it time to
        # reach the screen before the screendump that locates the window.
        cls.session._pump(2.0)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _screen(self):
        fd, path = tempfile.mkstemp(suffix=".ppm")
        os.close(fd)
        try:
            self.session.monitor.hmp(f"screendump {path}")
            return read_ppm(path)
        finally:
            os.unlink(path)

    def _failed(self) -> bytes:
        """The first FAILURES line since the drags began, or b""."""
        output = bytes(self.session.buf[self.mark :])
        return next((f for f in FAILURES if f in output), b"")

    def _move(self, dx: int, dy: int) -> bool:
        """Move the pointer by (dx, dy); False once a failure is on the
        console. The failure halts the system within seconds, and the monitor
        stops answering when QEMU exits, so every step checks first."""
        mon = self.session.monitor
        while dx or dy:
            if self._failed():
                return False
            step_x = max(-MOUSE_STEP, min(MOUSE_STEP, dx))
            step_y = max(-MOUSE_STEP, min(MOUSE_STEP, dy))
            mon.hmp(f"mouse_move {step_x} {step_y}")
            dx -= step_x
            dy -= step_y
            # Read the console between steps; a plain sleep leaves it unread.
            self.session._pump(0.03)
        return not self._failed()

    def _aim(self, x: int, y: int):
        """Bring the pointer to (x, y), reading back where it went; returns
        where it ended (None when no cursor was found)."""
        at = None
        for _ in range(AIM_ROUNDS):
            at = find_cursor(*self._screen())
            if at is None or at == (x, y):
                return at
            if not self._move(x - at[0], y - at[1]):
                return at
            self.session._pump(0.3)
        return find_cursor(*self._screen())

    def _drag(self, dx: int, dy: int) -> bool:
        """Press on the pointer's spot, move by (dx, dy), release; False once
        a failure is on the console."""
        mon = self.session.monitor
        mon.hmp("mouse_button 1")
        self.session._pump(0.1)
        moved = self._move(dx, dy)
        if not moved:
            return False
        self.session._pump(0.1)
        mon.hmp("mouse_button 0")
        # Let the terminal take its resize event and map the new surface.
        self.session._pump(0.5)
        return not self._failed()

    def _grid_since(self, start: int):
        """(cols, rows) of the last grid the terminal logged after `start`,
        or None."""
        found = list(GRID.finditer(bytes(self.session.buf[start:])))
        return (int(found[-1].group(1)), int(found[-1].group(2))) if found else None

    def _window(self):
        """The focused window's outline, or None."""
        return focused_window(*self._screen())

    def _resize(self, dx: int, dy: int) -> str:
        """Drag the focused window's resize handle by (dx, dy) until its
        outline changes; "" once it did, otherwise what went wrong."""
        for attempt in range(DRAG_ATTEMPTS):
            rect = self._window()
            if rect is None:
                return "no focused window on screen"
            handle = (rect[2] - HANDLE_INSET, rect[3] - HANDLE_INSET)
            at = self._aim(*handle)
            if self._failed():
                return "a failure is on the console"
            if at != handle:
                return (
                    f"the pointer did not reach the resize handle of {rect} (at {at})"
                )
            if not self._drag(dx, dy):
                return "a failure is on the console"
            after = self._window()
            self.trace.append(
                f"drag ({dx:+d},{dy:+d}) try {attempt}: {rect} pointer {at} -> {after}"
            )
            if after != rect:
                return ""
        return f"the window kept its outline {rect} over {DRAG_ATTEMPTS} drags"

    def _evidence(self) -> str:
        """What a failed resize leaves behind: the last drags, the process
        list, and where the screendump went."""
        lines = ["--- last drags ---", *self.trace[-6:]]
        if EVIDENCE:
            os.makedirs(EVIDENCE, exist_ok=True)
            path = os.path.join(EVIDENCE, "terminal_resize.ppm")
            self.session.monitor.hmp(f"screendump {path}")
            lines.append(f"screendump: {path}")
        listed = self.session.send_command("ps", timeout_s=20)
        self.session._pump(3.0)
        lines += [
            "--- ps ---",
            bytes(self.session.buf[listed:]).decode(errors="replace"),
        ]
        return "\n".join(lines)

    @flaky(issue=424)
    def test_repeated_resizes_keep_the_system_running(self):
        """Many press-drag-release resizes: no mapping failure, no dead
        unit, and the shell is still there."""
        self.assertGreater(
            self.shell_pid,
            0,
            f"the terminal never reported its session\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertIsNotNone(self.session.monitor, "the monitor is not connected")

        before = self._window()
        self.assertIsNotNone(before, "no focused window on screen")

        self.mark = self.session.mark()
        self.trace = []
        problem = ""
        for _ in range(ROUNDS):
            problem = self._resize(-DRAG_X, -DRAG_Y) or self._resize(DRAG_X, DRAG_Y)
            if problem:
                break
        prior = self._grid_since(0) or OPENING_GRID
        last_shrink = self.session.mark()
        problem = problem or self._resize(-DRAG_X, -DRAG_Y)
        self.assertEqual(
            problem,
            "",
            f"resizing failed: {problem}; console: {self._failed()!r}\n"
            f"--- tail ---\n{self.session.tail()}\n{self._evidence() if problem else ''}\n",
        )

        after = self._window()
        self.assertIsNotNone(
            after,
            f"no focused window on screen after the drags (before: {before})\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertLess(
            after[2],
            before[2] - DRAG_X // 2,
            f"the window did not shrink ({before} -> {after}): the drags never "
            "reached the resize handle, so nothing was tested",
        )

        self.assertEqual(
            self._failed(),
            b"",
            f"resizing failed\n--- tail ---\n{self.session.tail()}\n",
        )

        self.session.expect_from(last_shrink, GRID, timeout_s=20)
        shrunk = self._grid_since(last_shrink)
        self.assertTrue(
            shrunk is not None and shrunk[0] < prior[0] and shrunk[1] < prior[1],
            f"the grid did not follow the shrunk window: {prior} -> {shrunk}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

        listed = self.session.send_command("ps", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(
                listed, ps_row(self.shell_pid, "cli"), timeout_s=20
            ),
            f"the terminal's shell (pid {self.shell_pid}) is gone\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def _ps(self) -> bytes:
        """One `ps` listing, read up to the next prompt."""
        listed = self.session.send_command("ps", timeout_s=20)
        self.session.expect_from(listed, b"wamos> ", timeout_s=20)
        return bytes(self.session.buf[listed:])

    def _typed_command_runs(self) -> bool:
        """Type `spawn linmem_hold` into the window; True once `ps` lists one
        more linmem-hold started by the shell than before."""
        child = ps_child(self.shell_pid, "linmem-hold")
        before = len(child.findall(self._ps()))
        for name in sendkey_names("spawn linmem_hold\n"):
            self.session.monitor.hmp(f"sendkey {name}")
            self.session._pump(0.1)
        for _ in range(10):
            if len(child.findall(self._ps())) > before:
                return True
            self.session._pump(1.0)
        return False

    def _click(self):
        """Press and release the left button where the pointer is, and let
        the frame it causes reach the screen."""
        self.session.monitor.hmp("mouse_button 1")
        self.session._pump(0.1)
        self.session.monitor.hmp("mouse_button 0")
        self.session._pump(0.5)

    def _click_on_desktop(self, rect) -> bool:
        """Click below the window `rect`, near the screen's bottom corners,
        until no window is focused; False when no spot did that."""
        width, height, _ = self._screen()
        spots = [
            (DESKTOP_INSET, height - DESKTOP_INSET),
            (width - DESKTOP_INSET, height - DESKTOP_INSET),
        ]
        for spot in spots:
            if rect[1] <= spot[1] <= rect[3] and rect[0] <= spot[0] <= rect[2]:
                continue
            for _ in range(DRAG_ATTEMPTS):
                if self._aim(*spot) != spot:
                    break
                self._click()
                if self._window() is None:
                    return True
        return False

    def test_a_click_in_the_margin_keeps_the_keys(self):
        """A click on the window's margin, beside the grid, leaves the grid
        with the keyboard: a command typed next runs in the shell.

        Sorted before the resize case, so the window has its opening size.

        Regression: #431 -- the margin is the root panel, which takes no keys,
        and a press there cleared libui's keyboard focus: nothing typed after
        it reached the shell until the grid itself was clicked."""
        self.assertGreater(
            self.shell_pid,
            0,
            f"the terminal never reported its session\n--- tail ---\n{self.session.tail()}\n",
        )
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        self.trace = []
        rect = self._window()
        self.assertIsNotNone(rect, "no focused window on screen")

        # Every press must be seen to arrive: the terminal opens with its
        # grid focused, so a margin press the guest dropped would leave
        # typing working and prove nothing. A press on the desktop takes
        # window focus away (no FOCUS_BORDER left on screen); the margin
        # press then gives it back, and the border's return shows the
        # compositor took that press -- the same notify that hands it to
        # the terminal.
        blurred = self._click_on_desktop(rect)
        self.assertTrue(
            blurred,
            f"no click on the desktop took the focus away from {rect}\n"
            f"--- tail ---\n{self.session.tail()}\n{self._evidence()}\n",
        )
        margin = (rect[0] + MARGIN_FROM_LEFT, (rect[1] + rect[3]) // 2)
        refocused = False
        for _ in range(DRAG_ATTEMPTS):
            at = self._aim(*margin)
            self.assertEqual(
                at,
                margin,
                f"the pointer did not reach the margin of {rect}\n"
                f"--- tail ---\n{self.session.tail()}\n{self._evidence()}\n",
            )
            self._click()
            if self._window() == rect:
                refocused = True
                break
        self.assertTrue(
            refocused,
            f"no click on the margin of {rect} reached the compositor\n"
            f"--- tail ---\n{self.session.tail()}\n{self._evidence()}\n",
        )
        self.assertTrue(
            self._typed_command_runs(),
            f"typing after a click in the margin started no linmem-hold in the "
            f"shell (pid {self.shell_pid})\n--- tail ---\n{self.session.tail()}\n",
        )

    # Shares the session the resize drags leave behind: when those lose the
    # window's focus (#424), the typing this case starts goes nowhere.
    @flaky(issue=424)
    def test_the_close_button_ends_the_session(self):
        """A click on the close button ends the terminal and its shell; a
        process the shell started keeps running.

        Sorted after the resize case, whose window it closes: the command is
        typed after the drags.

        Regression: #430 -- the compositor delivered the press on the resize
        handle to the window's content as well. It landed on the terminal's
        root panel beside the grid, which takes no keys, so libui cleared
        keyboard focus: after a resize, nothing typed reached the shell."""
        self.assertGreater(
            self.shell_pid,
            0,
            f"the terminal never reported its session\n--- tail ---\n{self.session.tail()}\n",
        )
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")

        self.assertTrue(
            self._typed_command_runs(),
            f"typing after the drags started no linmem-hold in the shell "
            f"(pid {self.shell_pid})\n--- tail ---\n{self.session.tail()}\n",
        )

        self.trace = []
        rect = self._window()
        self.assertIsNotNone(rect, "no focused window on screen")
        button = (rect[2] - CLOSE_FROM_RIGHT, rect[1] + CLOSE_FROM_TOP)
        at = self._aim(*button)
        self.assertEqual(
            at,
            button,
            f"the pointer did not reach the close button of {rect}\n"
            f"--- tail ---\n{self.session.tail()}\n{self._evidence()}\n",
        )
        mark = self.session.mark()
        mon.hmp("mouse_button 1")
        self.session._pump(0.1)
        mon.hmp("mouse_button 0")
        self.assertTrue(
            self.session.expect_from(mark, CLOSE_REQUESTED, timeout_s=30),
            f"the click did not close the window\n"
            f"--- tail ---\n{self.session.tail()}\n{self._evidence()}\n",
        )

        listing = b""
        for _ in range(10):
            listing = self._ps()
            if not ps_row(self.shell_pid, "cli").search(listing) and not ps_named(
                "terminal"
            ).search(listing):
                break
            self.session._pump(1.0)
        self.assertIsNone(
            ps_row(self.shell_pid, "cli").search(listing),
            f"the shell (pid {self.shell_pid}) outlived its slot\n"
            f"--- ps ---\n{listing.decode(errors='replace')}\n",
        )
        self.assertIsNone(
            ps_named("terminal").search(listing),
            f"the terminal outlived its window\n"
            f"--- ps ---\n{listing.decode(errors='replace')}\n",
        )
        self.assertIsNotNone(
            ps_named("linmem-hold").search(listing),
            f"the shell's linmem-hold ended with the session\n"
            f"--- ps ---\n{listing.decode(errors='replace')}\n",
        )


if __name__ == "__main__":
    unittest.main()
