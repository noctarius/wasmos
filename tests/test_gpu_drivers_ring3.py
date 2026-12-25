"""The framebuffer drivers run in ring 3 / EL0 (#175 P5; docs/architecture/11-
ring3-isolation-and-separation.md, "Native Service Isolation").

framebuffer (UEFI GOP / virtio-gpu scanout), framebuffer_pci (Bochs VBE) and
framebuffer_ramfb (QEMU ramfb) are native `.wap` drivers built for the ring-3
loader (src/drivers/gpu/*/BUILD.py, native(ring3=True)). Each one that serves
the display in a machine configuration reports ring 3 in /sys/proc/<pid>/ring:

- x86_64 with its standard VGA: fbpci, which changes modes through Bochs VBE
  register writes on its I/O region (test_vt_mode_regrid.py checks the
  scanout follows);
- aarch64 with virtio-gpu: framebuffer, the text console on the scanout the
  loader hands over;
- aarch64 with ramfb: fbramfb, which changes modes through fw_cfg DMA
  (test_ramfb_mode.py checks the scanout follows).

What each draws is checked by the graphics-and-input and desktop-and-vt
batteries.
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
    QemuSession,
    default_config,
    guest_arch,
    requires_arch,
    requires_package,
)

PROMPT = b"wamos> "

# The driver serving the default display of each architecture, by the process
# name `ps tree` prints.
DEFAULT_DISPLAY_DRIVER = {"x86_64": "fbpci", "aarch64": "framebuffer"}


class _DriverRingTest(unittest.TestCase):
    session = None

    @classmethod
    def _boot(cls, cfg):
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.addClassCleanup(cls._stop_session)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def _stop_session(cls):
        try:
            cls.session.send("halt")
        except RuntimeError:
            pass
        cls.session.close()

    def _output(self, command: str) -> bytes:
        """What `command` printed up to the next prompt."""
        start = self.session.send_command(command, timeout_s=60)
        if not self.session.expect_from(start, PROMPT, timeout_s=60):
            self.fail(f"no prompt after {command!r}\n{self.session.tail()}")
        out = bytes(self.session.buf[start:])
        return out[: out.index(PROMPT)].replace(b"\r\n", b"\n")

    def _value(self, path: str) -> bytes:
        """What `cat path` printed, without the log lines sharing the console."""
        out = self._output(f"cat {path}")
        out = out[: out.rfind(b"\n") + 1]
        lines = [ln for ln in out.split(b"\n") if ln and not ln.startswith(b"[")]
        return lines[-1].strip() if lines else b""

    def _pid_of(self, name: str, timeout_s: float = 30.0) -> str:
        """The pid `ps tree` lists for the live process named `name`, asked
        again until it appears or `timeout_s` runs out: device-manager spawns
        the drivers, which may come after the prompt."""
        deadline = time.monotonic() + timeout_s
        while True:
            tree = self._output("ps tree")
            pids = re.findall(
                rb"(?m)^[ |`\\-]*" + re.escape(name.encode()) + rb" \(pid (\d+)", tree
            )
            if pids or time.monotonic() >= deadline:
                break
            time.sleep(1.0)
        self.assertEqual(
            len(pids),
            1,
            f"expected one {name!r} process in:\n{tree.decode(errors='replace')}",
        )
        return pids[0].decode()

    def _assert_ring3(self, name: str) -> None:
        pid = self._pid_of(name)
        self.assertEqual(
            self._value(f"/sys/proc/{pid}/ring"),
            b"3",
            f"{name} (pid {pid}) does not run in ring 3",
        )


class DefaultDisplayDriverRing3Test(_DriverRingTest):
    """The driver of the architecture's default display runs in ring 3.

    Both packages are always built: WASMOS_REQUIRED_DRIVERS (src/drivers/
    Kconfig) selects WASMOS_DRV_FB_PCI and WASMOS_DRV_FRAMEBUFFER, so no tree
    lacks them and the class needs no requires_package guard."""

    @classmethod
    def setUpClass(cls):
        cls._boot(default_config())

    def test_display_driver_runs_in_ring3(self):
        self._assert_ring3(DEFAULT_DISPLAY_DRIVER[guest_arch()])


@requires_arch(
    "aarch64", reason="ramfb is configured through the fw_cfg DMA of QEMU virt"
)
@requires_package("system/drivers/fbramfb.wap")
class RamfbDriverRing3Test(_DriverRingTest):
    """fbramfb, serving a ramfb display, runs in ring 3."""

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cfg.display_devices = ("-device", "ramfb")
        cls._boot(cfg)

    def test_ramfb_driver_runs_in_ring3(self):
        self._assert_ring3("fbramfb")


if __name__ == "__main__":
    unittest.main()
