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

from qemu_test_framework import QemuSession, default_config

ALPHABET = b"abcdefghijklmnopqrstuvwxyz0123456789"
# The background flood: 200-character lines (console_flood's longest), as many
# as console_flood numbers, so it normally runs through every restart and the
# session is stopped under it.
LENGTH = 200
PAYLOAD = (ALPHABET * 6)[:LENGTH]
COUNT = 99999
# Restarts under the flood, four being what the supervisor allows before its
# intensity window (5 ends in 60 s) gives up on the unit. Each init() overlaps
# a byte in flight only by chance, so one restart alone misses often.
RESTARTS = 4
# After each restart a tagged foreground flood of these 36-character lines runs:
# it is the wait before the next restart, and more output in flight while the
# successor starts.
TAGS = "BCDE"
TAGGED_COUNT = 1500
# Background lines required past the script's end, so the bytes the last
# init() overlapped have all reached the host.
SETTLE_LINES = 300
READY = b"[serial] driver ready"
DONE = b"takeover-script-done"

RULES = os.path.join("system", "devmgr", "rules", "default.rules")
DRIVERS = ('RUN+="system/drivers/uart16550.wap"', 'RUN+="system/drivers/pl011.wap"')
SUPERVISED = 'ENV{RESTART}="on-failure", '
# Runs from the shell (`source`), so nothing is typed while the floods run: the
# vt serves input slowly under a flood that keeps it busy, and a command typed
# then can wait longer than any timeout here.
SCRIPT_NAME = "serial_takeover.rc"
SCRIPT = (
    f"spawn console_flood {COUNT} {LENGTH}\n"
    + "".join(
        f"exec svc kill ${{TAKEOVER_UNIT}}\nexec console_flood {TAGGED_COUNT} 36 {tag}\n"
        for tag in TAGS[:RESTARTS]
    )
    + f"echo {DONE.decode()}\n"
)


def _esp_for_takeover(esp_dir: str, into: str) -> str:
    """A copy of `esp_dir` whose boot rules hand the serial driver to the
    supervisor, so `svc kill` restarts it (the shipped rules spawn it
    unsupervised), and which carries the restart script at its root."""
    copy = os.path.join(into, "esp")
    shutil.copytree(esp_dir, copy)
    path = os.path.join(copy, RULES)
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if not any(run in text for run in DRIVERS):
        raise AssertionError(f"{RULES} no longer carries a serial driver rule")
    for run in DRIVERS:
        text = text.replace(run, SUPERVISED + run)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)
    with open(os.path.join(copy, SCRIPT_NAME), "w", encoding="utf-8") as handle:
        handle.write(SCRIPT)
    return copy


def _around(out: bytes, prefix: bytes, number) -> str:
    """The console output around flood line `number`, for a failure report."""
    if number is None:
        return ""
    at = out.find(prefix + b" %05d " % number)
    if at < 0:
        return ""
    return "\n--- around it ---\n" + out[max(0, at - 300) : at + 500].decode(
        "utf-8", errors="replace"
    )


class SerialTakeoverTxTest(unittest.TestCase):
    """Console output written while the serial driver takes over its UART
    reaches the line whole.

    The console UART has writers besides the driver: until the vt registers its
    console ring the kernel transmits on it, and after that the kernel transmits
    the vt's serial-bound slot (serial_owner_write) -- from any CPU, and with no
    lock the driver shares. A driver restart runs init() against that writer, so
    this floods the console, restarts the driver under the flood, and requires
    every line to arrive exactly once and unaltered. The shipped rules do not
    supervise the serial driver, so this boots a private copy of the ESP whose
    rule does. On aarch64 the driver is the PL011 backend, whose init() lost
    nothing here before #739's fix either; the case guards it all the same.

    Regression: #739 -- uart16550's init() set DLAB and rewrote the divisor and
    then wrote FCR 0xC5, whose bit 2 clears the transmit FIFO. A byte another
    CPU sent while DLAB was set went into the divisor latch instead of the
    transmit holding register, and whatever sat in the transmit FIFO was
    discarded, so a console line printed during the takeover was lost or came
    out with bytes missing (`[virtio-gpu] preseing for client` in PR #734's CI).
    """

    def test_output_survives_driver_restarts(self) -> None:
        cfg = default_config()
        work_dir = tempfile.mkdtemp(prefix="wasmos-serial-takeover-")
        self.addCleanup(shutil.rmtree, work_dir, ignore_errors=True)
        esp = _esp_for_takeover(cfg.esp_dir, work_dir)
        session = QemuSession(replace(cfg, esp_dir=esp), timeout_s=300, echo=False)
        try:
            session.start()
            session.require_prompt()
            start = session.send_command("svc list", timeout_s=20)
            self.assertTrue(session.expect_from(start, b"wamos> ", timeout_s=30))
            listing = session.buf[start:].decode("utf-8", errors="replace")
            units = [
                line.split()[0]
                for line in listing.splitlines()
                if line.startswith(("uart16550@", "pl011@"))
            ]
            self.assertEqual(
                len(units),
                1,
                f"the console UART is not one supervised unit:\n{listing}",
            )
            start = session.send_command(
                f"export TAKEOVER_UNIT={units[0]}", timeout_s=20
            )
            self.assertTrue(session.expect_from(start, b"wamos> ", timeout_s=30))

            flood = session.send_command(f"source /boot/{SCRIPT_NAME}", timeout_s=20)
            # The script's closing line is console output like any other: when
            # it never arrives, the lines checked below say what else was lost.
            finished = session.expect_from(flood, DONE, timeout_s=300)
            done = session.buf.find(DONE, flood) if finished else len(session.buf)
            during = bytes(session.buf[flood:done])
            restarts = during.count(READY)
            self.assertGreater(
                restarts,
                0,
                "no restarted driver came up while the flood ran, so this run did "
                "not exercise the takeover",
            )
            seen = [int(n) for n in re.findall(rb"flood (\d{5}) ", during)]
            self.assertTrue(seen, "the background flood was not running")
            last = max(seen)
            background_done = re.search(rb"flood done", during)
            if background_done:
                last = COUNT
                out = during[: background_done.start()]
            elif finished:
                # Wait until the background flood is SETTLE_LINES past the
                # script's end, or done. Any of ten consecutive lines ends the
                # wait, so one lost line does not read as a stalled flood.
                last = min(last + SETTLE_LINES, COUNT - 10)
                past = re.compile(
                    b"flood (?:("
                    + b"|".join(b"%05d" % (last + i) for i in range(10))
                    + b") |done)"
                )
                if not session.expect_from(done, past, timeout_s=120):
                    self.fail(f"the background flood stopped (no line {last})")
                out = bytes(session.buf[flood:])
                end = past.search(out, done - flood)
                last = int(end.group(1)) if end.group(1) else COUNT
                out = out[: end.start()]
            else:
                out = during

            for tag in TAGS[:RESTARTS]:
                self._check(
                    out, b"flood" + tag.encode(), ALPHABET, TAGGED_COUNT, restarts
                )
            self._check(out, b"flood", PAYLOAD, last, restarts)
            self.assertTrue(
                finished,
                f"the restart script's closing line never arrived\n--- end of output ---\n"
                f"{during[-1500:].decode('utf-8', errors='replace')}",
            )
        finally:
            session.force_stop()
            session.close()

    def _check(
        self, out: bytes, prefix: bytes, payload: bytes, count: int, restarts: int
    ):
        """Lines `prefix` 0..count-1 each arrived once, in order, unaltered."""
        found = re.findall(re.escape(prefix) + rb" (\d{5}) ([^\r\n]*)", out)
        # Lines numbered past `count` are still in flight at the cut.
        lines = [(int(n), p) for n, p in found if int(n) < count]
        broken = [(n, p) for n, p in lines if p != payload]
        numbers = [n for n, _ in lines]
        missing = sorted(set(range(count)) - set(numbers))
        context = f" ({prefix.decode()} lines, across {restarts} driver restart(s))"
        self.assertEqual(
            broken[:3],
            [],
            f"{len(broken)} line(s) reached the host with bytes altered{context}"
            f"{_around(out, prefix, broken[0][0] if broken else None)}",
        )
        self.assertEqual(
            missing[:10],
            [],
            f"{len(missing)} line(s) never reached the host{context}"
            f"{_around(out, prefix, missing[0] - 1 if missing else None)}",
        )
        self.assertEqual(
            numbers, list(range(count)), f"every line arrives once, in order{context}"
        )


if __name__ == "__main__":
    unittest.main()
