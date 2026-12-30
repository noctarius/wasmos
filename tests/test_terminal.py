"""The graphical terminal hosts a shell on a vt pseudo slot.

terminal is a libui window whose content is the slot's grid, so nothing the
shell inside it prints reaches a serial line. Two channels are observable
instead:

- The terminal's own console, the slot it was started from: once the window
  is open, it opens a pseudo slot, lends the vt its grid, spawns cli.wap pinned
  to the slot and reports "[terminal] session on slot <n>, shell pid <p>". A
  failed step reports "[terminal] <step> failed: <status>" and closes the
  window. It also logs the view it shows when that changes ("[terminal] view
  <lines back>"), 0 being the live screen.
- `ps` on the serial console, which lists every process with its parent. The
  shell is a process; so is whatever the shell starts for a command typed into
  the window, with the shell as its parent.
- /sys/tty on the serial console (docs/architecture/40-sysfs.md, "`tty/`"):
  vt registers the pseudo slot's directory when the terminal opens it -- kind
  `pseudo`, the window's geometry, the shell as its reader and the terminal as
  its owner -- and removes it when the session ends.

Keys are typed with the monitor's `sendkey`: the keyboard reaches the vt, the
vt forwards it to the compositor while the GUI slot is visible, and the
compositor gives it to the focused window, which is the terminal, the newest
one. The terminal turns each key into the bytes a serial terminal would send
and feeds them to the slot with VT_PTY_INPUT.

Regression: the shell exited the moment it started ("[pm] refused
system.control to cli: the requester holds neither it nor spawn.grant"): the
process manager grants a child only capabilities its spawner holds, and the
terminal held none of the shell's, so the session line appeared and the shell
was already gone. It cost every session its shell.

Why this test needs a DISPLAY: the terminal opens a compositor window before it
talks to the vt, and without a framebuffer the compositor has no window to give
it. `display = "none"` keeps the display device without opening a host window.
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
    await_desktop_apps,
    default_config,
    requires_package,
)

# Anchored on the line end, so a read that stops inside the pid cannot match a
# prefix of it.
SESSION = re.compile(rb"\[terminal\] session on slot (\d+), shell pid (\d+)\r?\n")
STEP_FAILED = re.compile(rb"\[terminal\] [^\r\n]* failed: -?\d+")
SHELL_EXITED = b"[terminal] shell exited"
# The view the terminal shows, logged when it changes: lines back from the
# live screen.
VIEW = re.compile(rb"\[terminal\] view (\d+)\r?\n")
SHELL_EXITED_CLEANLY = re.compile(rb"\[terminal\] shell exited: 0\r?\n")
# What the shell on a fixed console answers `exit` with.
EXIT_REFUSED = b"exit: this console has no other shell"


def ps_row(pid: int, name: str) -> "re.Pattern[bytes]":
    """A `ps` table row for `pid` named `name`: the pid first, the name last."""
    return re.compile(rb"(?m)^\s*%d\s+\d+\s.*\s%s\r?$" % (pid, name.encode()))


def ps_child(ppid: int, name: str) -> "re.Pattern[bytes]":
    """A `ps` table row for a process named `name` whose parent is `ppid`."""
    return re.compile(rb"(?m)^\s*\d+\s+%d\s.*\s%s\r?$" % (ppid, name.encode()))


def ps_pid_of(listing: bytes, name: str) -> int:
    """The pid of the first `ps` row named `name`, 0 when there is none."""
    match = re.search(rb"(?m)^\s*(\d+)\s+\d+\s.*\s%s\r?$" % name.encode(), listing)
    return int(match.group(1)) if match else 0


def sendkey_names(text: str) -> list:
    """The monitor's sendkey names that type `text` (lower case, digits,
    space, '/', '_' and newline)."""
    names = []
    for ch in text:
        if ch == " ":
            names.append("spc")
        elif ch == "\n":
            names.append("ret")
        elif ch == "/":
            names.append("slash")
        elif ch == "_":
            names.append("shift-minus")
        elif ch.isalnum() and ch == ch.lower():
            names.append(ch)
        else:
            raise ValueError(f"no sendkey name for {ch!r}")
    return names


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
class TerminalTest(unittest.TestCase):
    """terminal opens a pseudo slot, starts a shell on it and types into it."""

    session: QemuSession
    shell_pid: int = 0
    session_output: bytes = b""

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # -nographic removes the display device; without it the compositor
        # never owns a framebuffer and the terminal never gets a window.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=200)
        # A demo window presenting after the terminal's would take its focus.
        await_desktop_apps(cls.session)
        start = cls.session.send_command("spawn terminal")
        if cls.session.expect_from(start, SESSION, timeout_s=90):
            match = SESSION.search(bytes(cls.session.buf[start:]))
            cls.shell_pid = int(match.group(2))
        cls.session_output = bytes(cls.session.buf[start:])

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _require_session(self):
        failed = STEP_FAILED.search(self.session_output)
        self.assertIsNone(
            failed,
            f"a terminal step failed: {failed.group(0) if failed else b''!r}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        self.assertGreater(
            self.shell_pid,
            0,
            f"the terminal never reported its session\n--- tail ---\n{self.session.tail()}\n",
        )

    def test_starts_a_shell_on_a_pseudo_slot(self):
        """The session line names a slot past the fixed four and a live shell."""
        self._require_session()
        match = SESSION.search(self.session_output)
        self.assertGreaterEqual(int(match.group(1)), 4, "the slot is not a pseudo slot")

        listed = self.session.send_command("ps", timeout_s=20)
        running = self.session.expect_from(
            listed, ps_row(self.shell_pid, "cli"), timeout_s=20
        )
        self.assertNotIn(
            SHELL_EXITED,
            bytes(self.session.buf),
            f"the shell exited\n--- tail ---\n{self.session.tail()}\n",
        )
        self.assertTrue(
            running,
            f"ps shows no shell with pid {self.shell_pid}\n--- tail ---\n{self.session.tail()}\n",
        )

    def _console(self, cmd: str) -> bytes:
        """What `cmd` on the serial console printed before the next prompt,
        without the log lines ("[name] ...") that share the console."""
        start = self.session.send_command(cmd, timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            f"no prompt after {cmd!r}\n--- tail ---\n{self.session.tail()}\n",
        )
        out = bytes(self.session.buf[start:])
        cut = out.index(b"wamos> ")
        line_start = out.rfind(b"\n", 0, cut)
        out = out[: line_start + 1 if line_start >= 0 else 0].replace(b"\r\n", b"\n")
        lines = out.split(b"\n")
        return b"\n".join(ln for ln in lines if ln and not ln.startswith(b"[")).strip()

    def _slot_dir(self) -> str:
        return f"/sys/tty/{int(SESSION.search(self.session_output).group(1))}"

    def test_a_command_typed_into_the_window_runs_in_its_shell(self):
        """`spawn linmem_hold` typed into the window starts it as the shell's
        child. linmem_hold blocks for good and opens no window, so the
        terminal keeps keyboard focus for the cases after this one."""
        self._require_session()
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        for name in sendkey_names("spawn linmem_hold\n"):
            mon.hmp(f"sendkey {name}")
            # Read the console for the key-release interval; a plain sleep
            # would leave it unread (as tests/test_cli_echo_match.py does).
            self.session._pump(0.1)
        child = ps_child(self.shell_pid, "linmem-hold")
        found = False
        for _ in range(10):
            listed = self.session.send_command("ps", timeout_s=20)
            if self.session.expect_from(listed, child, timeout_s=3):
                found = True
                break
        self.assertTrue(
            found,
            f"ps shows no linmem-hold started by the shell (pid {self.shell_pid})\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_paging_back_shows_earlier_output(self):
        """`ps` typed into the window prints more lines than the window
        holds; Shift+Page Up then views the lines that scrolled off, and
        Shift+Page Down returns to the live screen."""
        self._require_session()
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        for name in sendkey_names("ps\n"):
            mon.hmp(f"sendkey {name}")
            self.session._pump(0.1)
        # The listing has to scroll through the window before there is
        # anything to page back to.
        self.session._pump(3.0)
        mark = self.session.mark()
        mon.hmp("sendkey shift-pgup")
        self.assertTrue(
            self.session.expect_from(mark, VIEW, timeout_s=20),
            f"Shift+Page Up changed no view\n--- tail ---\n{self.session.tail()}\n",
        )
        back = int(VIEW.search(bytes(self.session.buf[mark:])).group(1))
        self.assertGreater(back, 0, "the view did not move back")
        mark = self.session.mark()
        mon.hmp("sendkey shift-pgdn")
        self.assertTrue(
            self.session.expect_from(
                mark, re.compile(rb"\[terminal\] view 0\r?\n"), timeout_s=20
            ),
            f"Shift+Page Down did not return to the live screen\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_sys_tty_describes_the_pseudo_slot(self):
        """/sys/tty/<n> for the session's slot: kind pseudo, a geometry, the
        shell's pid as its reader, and the terminal's pid as its owner."""
        self._require_session()
        slot = self._slot_dir()
        number = slot.rsplit("/", 1)[1].encode()
        self._console("cd /sys/tty")
        listed = self._console("ls")
        self._console("cd /")
        self.assertIn(number, [t.rstrip(b"/") for t in listed.split()], listed)
        self.assertEqual(self._console(f"cat {slot}/kind"), b"pseudo")
        self.assertRegex(self._console(f"cat {slot}/cols"), rb"^[1-9][0-9]*$")
        self.assertRegex(self._console(f"cat {slot}/rows"), rb"^[1-9][0-9]*$")
        self.assertRegex(
            self._console(f"cat {slot}/mode"), rb"^(cooked|raw), echo (on|off)$"
        )
        self.assertEqual(
            self._console(f"cat {slot}/shell"), str(self.shell_pid).encode()
        )
        terminal = ps_pid_of(self._console("ps"), "terminal")
        self.assertGreater(terminal, 0, "ps lists no terminal")
        self.assertEqual(self._console(f"cat {slot}/owner"), str(terminal).encode())

    def test_the_wheel_moves_the_view(self):
        """The mouse wheel over the window views earlier output: a notch up
        moves the view three lines back, a notch down returns. The pointer
        starts at the screen's centre, inside the terminal's content.

        Sorted after the paging case, whose `ps` filled the history."""
        self._require_session()
        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        mark = self.session.mark()
        # The monitor's dz > 0 is the wheel turned up (away from the user).
        mon.hmp("mouse_move 0 0 1")
        self.assertTrue(
            self.session.expect_from(
                mark, re.compile(rb"\[terminal\] view 3\r?\n"), timeout_s=20
            ),
            f"a wheel notch up did not view three lines back\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        mark = self.session.mark()
        mon.hmp("mouse_move 0 0 -1")
        self.assertTrue(
            self.session.expect_from(
                mark, re.compile(rb"\[terminal\] view 0\r?\n"), timeout_s=20
            ),
            f"a wheel notch down did not return to the live screen\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

    def test_typing_exit_ends_the_session(self):
        """`exit` ends the window's shell and the session with it; the serial
        console's shell, on a fixed slot, refuses it and keeps running.

        Sorted after the other cases, which need the session alive."""
        self._require_session()
        refused = self.session.send_command("exit", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(refused, EXIT_REFUSED, timeout_s=20),
            f"the console's shell did not refuse exit\n--- tail ---\n{self.session.tail()}\n",
        )
        alive = self.session.send_command("echo console-still-here", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(alive, b"console-still-here", timeout_s=20),
            f"the console's shell stopped answering\n--- tail ---\n{self.session.tail()}\n",
        )

        mon = self.session.monitor
        self.assertIsNotNone(mon, "the monitor is not connected")
        mark = self.session.mark()
        for name in sendkey_names("exit\n"):
            mon.hmp(f"sendkey {name}")
            self.session._pump(0.1)
        self.assertTrue(
            self.session.expect_from(mark, SHELL_EXITED_CLEANLY, timeout_s=30),
            f"the window's shell did not exit with status 0\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        listed = self.session.send_command("ps", timeout_s=20)
        self.session.expect_from(listed, b"wamos> ", timeout_s=20)
        self.assertIsNone(
            ps_row(self.shell_pid, "cli").search(bytes(self.session.buf[listed:])),
            f"the shell (pid {self.shell_pid}) is still listed\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )

        # The slot closed with the session, and vt unregistered its directory:
        # /sys/tty no longer lists it. A leaf of a closed slot reads "node
        # gone" whether or not the directory is unregistered, so only the
        # listing shows the unregister.
        slot = self._slot_dir()
        number = slot.rsplit("/", 1)[1].encode()
        gone = False
        listed = b""
        for _ in range(20):
            self._console("cd /sys/tty")
            listed = self._console("ls")
            self._console("cd /")
            names = [t.rstrip(b"/") for t in listed.split()]
            if b"visible" in names and number not in names:
                gone = True
                break
            self.session._pump(0.5)
        self.assertTrue(
            gone,
            f"/sys/tty still lists {slot} after the session ended: {listed!r}\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()
