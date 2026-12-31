#!/usr/bin/env python3
"""`settle` reports the console usable only once typed keys reach the shell.

The shell's prompt shows up before the serial driver that carries keystrokes to
it: device-manager keeps starting drivers after the first prompt, and the vt
repaints the prompt after every log line those drivers print. A readiness probe
that accepts any prompt therefore passes while nothing typed can arrive yet,
and the command a test types next waits unechoed in the UART until the serial
driver starts -- past the echo deadline when bring-up is slow.

These run on the host against a scripted guest: whether the serial driver is up
when the harness probes depends on boot timing a guest cannot be made to
reproduce on demand.

Regression: #782 -- run-qemu-ring3-test failed with "'halt' was never echoed"
in 5 of 8 x86_64 wasm3 TCG boots. settle() had sent an empty line and taken the
next prompt repaint (at ~25 s) as the shell answering, while the serial driver
came up only at ~50 s; the typed halt was echoed and powered the guest off after
the harness had given up. Cost: a red ring-3 gate on most runs, and the same
shape in every battery whose first command races bring-up (#534, #242).
"""

import os
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts.qemu_test_framework import QemuSession

PROMPT = b"/ wamos> "
# What the vt prints when a log line arrives while the prompt line is open
# (src/services/vt/vt_outmux.c): erase the line, the log line, the repaint.
REPAINT = (
    b"\r\x1b[K[device-manager] grant /wasmos/system/drivers/virtio_rng.wap\r\n" + PROMPT
)


class _Guest(QemuSession):
    """A QemuSession whose guest is a model of the console during bring-up.

    Until `input_after` pumps have passed, no serial driver runs: typed keys
    wait unread (as in the UART, which the driver drains when it starts) while
    log lines keep repainting the prompt. From then on the shell has every key,
    queued ones first, and echoes it as it does reading its slot raw
    (src/services/cli/cli.c, cli_input_char): a printable key as itself, a
    backspace on a non-empty line as "\\b \\b", Enter as a newline and the next
    prompt. Only the transport is modelled; settle is the method under test.
    """

    def __init__(self, input_after):
        self.buf = bytearray(PROMPT)
        self.timeout_s = 2
        self.input_after = input_after
        self.pumps = 0
        self.typed = bytearray()  # every key the harness typed, in order
        self.pending = bytearray()  # typed, not yet read by the shell
        self.line = bytearray()  # the shell's line

    def send_keys(self, keys: bytes) -> None:
        self.typed += keys
        self.pending += keys

    def send(self, line: str) -> None:
        self.send_keys(line.encode("utf-8") + b"\r\n")

    def _pump(self, timeout_s: float) -> None:
        time.sleep(0.005)
        self.pumps += 1
        if self.pumps < self.input_after:
            self.buf += REPAINT
            return
        for key in bytes(self.pending):
            if key in (0x0D, 0x0A):
                self.buf += b"\r\n" + PROMPT
                self.line.clear()
            elif key in (0x08, 0x7F):
                if self.line:
                    self.line.pop()
                    self.buf += b"\b \b"
            else:
                self.line.append(key)
                self.buf.append(key)
        self.pending.clear()

    def dump_stall_state(self, reason: str) -> str:
        return ""


NEVER = 1 << 30


class SettleProbeTest(unittest.TestCase):
    def test_prompt_repaints_without_an_echo_are_not_readiness(self):
        """No serial driver ever starts: every prompt on the console is a
        repaint, and nothing typed comes back. That console is not usable."""
        guest = _Guest(input_after=NEVER)
        ready = guest.settle(timeout_s=1)
        self.assertFalse(
            ready,
            "settle reported the console usable from prompt repaints while no "
            "typed key was ever echoed",
        )

    def test_readiness_waits_for_the_echo(self):
        """The serial driver starts late: settle returns only after the shell
        has echoed what the harness typed, not at the first repaint."""
        guest = _Guest(input_after=40)
        self.assertTrue(guest.settle(timeout_s=10), "the late echo was never seen")
        self.assertGreaterEqual(
            guest.pumps,
            40,
            "settle returned before the serial driver could deliver a key",
        )

    def test_the_probe_submits_nothing_and_leaves_the_line_empty(self):
        """The probe must not run anything: once the shell has read every key
        settle typed, its line is empty and no Enter was among them."""
        guest = _Guest(input_after=5)
        self.assertTrue(guest.settle(timeout_s=10))
        guest._pump(0)  # the shell reads whatever settle typed last
        self.assertNotIn(b"\r", bytes(guest.typed), "settle typed an Enter")
        self.assertNotIn(b"\n", bytes(guest.typed), "settle typed an Enter")
        self.assertEqual(
            bytes(guest.line),
            b"",
            f"settle left {bytes(guest.line)!r} on the shell's line",
        )

    def test_keys_typed_before_the_driver_are_not_typed_again(self):
        """Keys typed before the serial driver starts are delivered late, not
        lost, so a probe repeated while waiting would pile up on the line."""
        guest = _Guest(input_after=60)
        self.assertTrue(guest.settle(timeout_s=10))
        guest._pump(0)
        printable = bytes(k for k in guest.typed if k >= 0x20 and k != 0x7F)
        erased = sum(1 for k in guest.typed if k in (0x08, 0x7F))
        self.assertEqual(
            len(printable),
            erased,
            f"settle typed {printable!r} but erased only {erased} keys",
        )


if __name__ == "__main__":
    unittest.main()
