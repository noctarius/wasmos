"""The framebuffer is gated on `mmio.map` for every native image (#762;
docs/architecture/11-ring3-isolation-and-separation.md, "Native System
Calls").

Acquiring a BUFFER_KIND_FRAMEBUFFER object needs the `mmio.map` capability, and
registering as the framebuffer controller (console_register_fb) needs it too,
an endpoint of the caller's own, and a mapped framebuffer object of the
caller's own; framebuffer_info needs mmio.map too. The probe of
examples/c/native_ring3_probe declares only `ipc.basic`; its fb-gate mode asks
for all three and reports what it got. The session must have a framebuffer
that gfx-compositor mapped, so a refusal is the gate's. The ring-0 build has
no fault modes: at ring 0 a bad access would be the kernel's own fault. It runs
twice: built for the ring-3 loader (r3probe, the system calls) and for the
ring-0 loader (r0probe, the kernel-built driver API table). Both must be
refused. The ring-3 refusal of console_register_fb carries
WASMOS_ERR_KERNEL_NOT_AUTHORIZED; the ring-0 table answers a refusal with -1
(TODO(#583) in native_driver.c).

Regression: #762 -- the ring-0 table handed the framebuffer object to any
native image and recorded any native image's endpoint as the framebuffer
controller.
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

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
STATUS = re.compile(rb"status=(-?\d+)\.")
# WASMOS_ERR_KERNEL_NOT_AUTHORIZED: -((WASMOS_ERR_DOMAIN_KERNEL 19 << 16) | 4)
# (abi/errors.yaml).
NOT_AUTHORIZED = -((19 << 16) | 4)
# gfx-compositor's log lines (gfx_compositor.zig): the framebuffer driver
# answered its geometry probe, and mapping the framebuffer object failed.
FB_SERVED = b"[gfx] fb geometry cols/rows ok"
FB_MAP_FAILED = b"[gfx] framebuffer borrow failed"
# The ring-0 table's refusal (wasmos_driver_api_t, native ABI 21; TODO(#583)).
TABLE_REFUSAL = -1


@requires_package("/examples/probes/r3probe.wap")
@requires_package("/examples/probes/r0probe.wap")
class FramebufferGateTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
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

    def _run(self, cmd: str, timeout_s: int = 60) -> bytes:
        """Send `cmd` and return what it printed before the next prompt's line
        (the prompt is `<cwd> wamos> `)."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"no prompt after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        out = out[: out.index(PROMPT)]
        return out[: out.rfind(b"\n") + 1].replace(b"\r\n", b"\n")

    def _require_framebuffer(self):
        """The boot has a framebuffer with a driver serving it: gfx-compositor
        got its geometry from the framebuffer driver and mapped the object, so
        a refusal below is the gate's, not a missing backing."""
        self.assertTrue(
            self.session.expect(FB_SERVED, timeout_s=120),
            f"no framebuffer driver answered gfx-compositor\n{self.session.tail()}",
        )
        self.assertNotIn(FB_MAP_FAILED, bytes(self.session.buf))

    def _fb_gate(self, tag: str) -> tuple:
        """Run `<tag>.wap fb-gate` in the foreground: what it printed, the
        code console_register_fb refused with, and the exit status."""
        self._require_framebuffer()
        out = self._run(f"/examples/probes/{tag}.wap fb-gate")
        status = STATUS.search(self._run("echo status=${?}."))
        self.assertIsNotNone(status, "no exit status")
        self.assertNotIn(
            f"[{tag}] fb-gate register GRANTED".encode(),
            out,
            f"{tag} was made the framebuffer controller\n{out!r}",
        )
        self.assertNotIn(
            f"[{tag}] fb-gate acquire GRANTED".encode(),
            out,
            f"{tag} was given the framebuffer object\n{out!r}",
        )
        self.assertNotIn(
            f"[{tag}] fb-gate info GRANTED".encode(),
            out,
            f"{tag} was given the framebuffer geometry\n{out!r}",
        )
        self.assertIn(
            f"[{tag}] fb-gate info refused".encode(),
            out,
            f"{tag} did not report framebuffer_info\n{out!r}",
        )
        refused = re.search(
            rf"\[{tag}\] fb-gate register refused (-?\d+)".encode(), out
        )
        self.assertIsNotNone(refused, f"{tag} did not report the register\n{out!r}")
        self.assertIn(
            f"[{tag}] fb-gate acquire refused".encode(),
            out,
            f"{tag} did not report the acquire\n{out!r}",
        )
        return out, int(refused.group(1)), int(status.group(1))

    def test_a_ring0_table_refuses_the_framebuffer(self):
        """A ring-0 image without mmio.map gets neither the framebuffer object
        nor the controller role."""
        _, code, status = self._fb_gate("r0probe")
        self.assertEqual(code, TABLE_REFUSAL)
        self.assertEqual(status, 0)

    def test_c_ring0_probe_has_no_fault_modes(self):
        """The ring-0 build answers a fault mode with its usage: at ring 0 a
        bad access is the kernel's own fault. The shell answers afterwards."""
        out = self._run("/examples/probes/r0probe.wap fault-null")
        status = STATUS.search(self._run("echo status=${?}."))
        self.assertIn(b"[r0probe] usage:", out, f"r0probe ran fault-null\n{out!r}")
        self.assertNotIn(b"fault-null", out.split(b"usage:")[-1])
        self.assertIsNotNone(status, "no exit status")
        self.assertEqual(int(status.group(1)), 2)
        self.assertIn(b"still-alive", self._run("echo still-alive"))

    def test_b_ring3_calls_refuse_the_framebuffer(self):
        """A ring-3 image without mmio.map gets neither, and the register
        refusal is WASMOS_ERR_KERNEL_NOT_AUTHORIZED."""
        _, code, status = self._fb_gate("r3probe")
        self.assertEqual(code, NOT_AUTHORIZED)
        self.assertEqual(status, 0)


if __name__ == "__main__":
    unittest.main()
