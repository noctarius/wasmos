"""The workbench starts a privileged package for another process only once the
user says so (#557).

The workbench holds the console user's capabilities (svc.control,
keyring.admin, fs.inspect, system.control) so it can start the terminal from
its menu. A process asking it to start a package (WORKBENCH_IPC_LAUNCH_REQ)
could otherwise borrow that authority: /examples/probes/launch_request
(examples/c/launch_request) holds ipc.basic only, and asks for

  launch_probe.wap  declares nothing beyond ipc.basic: started at once, no
                    question asked;
  terminal.wap      declares the shell's capabilities, which the requester
                    does not hold: the workbench asks in a system-modal window
                    ("[workbench] asking: ..."), and nothing starts until the
                    answer. Esc cancels: nothing started, the requester is
                    answered WORKBENCH.CANCELLED, the modal state lifts. Enter
                    starts it, and the requester gets the pid.

  reg_privileged.wap  unsigned, declaring svc.control: asked about, and the
                    question says the package is from an unverified
                    publisher (the app registry's trust, #530); its
                    Applications entry carries the open padlock.

Regression: #557 -- any process could have the workbench start the terminal,
with the console user's authority, without the user's say.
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
    await_desktop_apps,
    default_config,
    requires_package,
)

TERMINAL = "/wasmos/system/utils/terminal.wap"
# abi/errors.yaml workbench (36).CANCELLED (4), packed: what a declined
# requester is answered.
WORKBENCH_CANCELLED = -((36 << 16) | 4)


@requires_package("system/drivers/virtio_gpu.wap", on=("aarch64",))
@requires_package(
    "system/services/workbench.wap",
    "system/utils/apps.wap",
    "system/utils/terminal.wap",
    "/examples/probes/launch_request.wap",
    "/examples/apps/launch_probe.wap",
    "/examples/apps/reg_privileged.wap",
    "system/services/appreg.wap",
)
class WorkbenchLaunchConfirmTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        # Windows need the compositor to own a framebuffer: -nographic would
        # remove the display device.
        cfg.nographic = False
        cfg.display = "none"
        cfg.enable_monitor = True
        cls.session = QemuSession(cfg, timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)
        # The fixtures are on /examples, which the registry's first pass does not
        # wait for.
        cls.session.require_examples_listed(workbench=True)
        await_desktop_apps(cls.session)
        if not cls.session.await_output(b"[workbench] applications:", timeout_s=120):
            raise RuntimeError(f"the workbench never scanned\n{cls.session.tail()}")

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def expect(self, start, needle, what):
        if not self.session.expect_from(start, needle, timeout_s=60):
            self.fail(
                f"{what}: {needle!r} never arrived\n--- tail ---\n{self.session.tail()}\n"
            )

    def ask_for_terminal(self):
        start = self.session.send_command(
            f"spawn /examples/probes/launch_request {TERMINAL}"
        )
        self.expect(
            start,
            b"[workbench] asking: launch-request wants to start terminal.wap",
            "the workbench did not ask",
        )
        self.expect(
            start, b"[gfx] system modal window", "the question is not system-modal"
        )
        # Regression: #596 -- the key was sent a fixed 2 s after the question
        # came up, and input answers it only PROMPT_ARM_MS (600 ms) after its
        # first frame, which a slow emulator draws well past that: the key was
        # ignored, nothing sent another, and the question stayed up. The keys
        # go once the workbench says the question can be answered.
        self.expect(start, b"[workbench] question armed", "the question never armed")
        return start

    def test_1_an_unprivileged_package_starts_at_once(self):
        start = self.session.send_command(
            "spawn /examples/probes/launch_request /examples/apps/launch_probe.wap"
        )
        self.expect(
            start, b"[test] launch_request pid=", "launch_probe was not started"
        )
        self.expect(start, b"[test] launch_probe argv=", "launch_probe never ran")
        self.assertNotIn(
            b"[workbench] asking",
            bytes(self.session.buf[start:]),
            "a package declaring nothing beyond ipc.basic was asked about",
        )

    def test_2_the_user_declines(self):
        start = self.ask_for_terminal()
        self.assertNotIn(
            b"[workbench] launch terminal.wap",
            bytes(self.session.buf[start:]),
            "the terminal was started before the user answered",
        )
        self.session.monitor.hmp("sendkey esc")
        self.expect(start, b"[workbench] cancelled terminal.wap", "Esc did not cancel")
        self.expect(
            start,
            f"[test] launch_request status={WORKBENCH_CANCELLED}".encode(),
            "the requester was not answered CANCELLED",
        )
        self.expect(
            start, b"[gfx] system modal lifted", "the modal state outlived the question"
        )
        tail = bytes(self.session.buf[start:])
        self.assertNotIn(
            b"[test] launch_request pid=", tail, "a declined launch started"
        )
        self.assertNotIn(
            b"[workbench] launch terminal.wap: ",
            tail.replace(b"[workbench] launch terminal.wap: -", b""),
            "a declined launch started",
        )

    def test_3_the_user_starts_it(self):
        start = self.ask_for_terminal()
        self.session.monitor.hmp("sendkey ret")
        self.expect(
            start, b"[workbench] confirmed terminal.wap", "Enter did not start it"
        )
        self.expect(start, b"[test] launch_request pid=", "the requester got no pid")
        self.expect(
            start, b"[gfx] system modal lifted", "the modal state outlived the question"
        )

    def test_4_forged_input_does_not_answer(self):
        """Regression: #589 -- the compositor took VT_IPC_KEY_FORWARD from any
        process, so the requester could answer the question itself with a
        forged Enter and start the terminal with the console user's authority."""
        start = self.session.send_command(
            f"spawn /examples/probes/launch_request --forge {TERMINAL}"
        )
        self.expect(
            start,
            b"[workbench] asking: launch-request wants to start terminal.wap",
            "the workbench did not ask",
        )
        self.expect(
            start, b"[test] launch_request forged enter", "the probe did not forge"
        )
        # Give a forged key every chance to be taken.
        time.sleep(3)
        self.assertNotIn(
            b"[workbench] confirmed terminal.wap",
            bytes(self.session.buf[start:]),
            "a forged Enter answered the question: the terminal started without the user",
        )
        self.session.monitor.hmp("sendkey esc")
        self.expect(start, b"[workbench] cancelled terminal.wap", "Esc did not cancel")

    def test_5_a_requester_holding_the_capabilities_is_not_asked(self):
        # `apps` holds the shell's capabilities when the shell starts it, so its
        # LAUNCH of the Terminal catalog entry is one it could have made itself.
        start = self.session.send_command("apps run Terminal", timeout_s=60)
        self.expect(
            start, b"[workbench] launch Terminal: ", "the terminal was not started"
        )
        tail = bytes(self.session.buf[start:])
        self.assertNotIn(
            b"[workbench] asking",
            tail,
            "a requester holding the capabilities was asked",
        )
        self.assertNotIn(b"[workbench] launch Terminal: -", tail, "the start failed")

    def test_6_an_unverified_package_is_marked(self):
        # The catalog is the app registry's once its listing has come.
        listed = re.compile(
            rb"\[workbench\] applications: \d+ \(registry generation \d+\)"
        )
        if not self.session.expect_from(0, listed, timeout_s=120):
            self.fail(f"the registry's listing never came\n{self.session.tail()}")
        out = bytes(self.session.buf)
        self.assertIn(b"[workbench] badge Registry Privileged: unverified", out)
        self.assertIn(b"[workbench] badge Registry Altered: altered", out)
        self.assertNotIn(
            b"[workbench] badge Launch Probe:", out, "a verified app was marked"
        )
        start = self.session.send_command(
            "spawn /examples/probes/launch_request /examples/apps/reg_privileged.wap"
        )
        self.expect(
            start,
            b"[workbench] asking: launch-request wants to start reg_privileged.wap",
            "the workbench did not ask",
        )
        self.expect(
            start,
            b"[workbench] reg_privileged.wap is from (unverified publisher)",
            "the question did not say the publisher is unverified",
        )
        self.expect(start, b"[workbench] question armed", "the question never armed")
        self.session.monitor.hmp("sendkey esc")
        self.expect(
            start, b"[workbench] cancelled reg_privileged.wap", "Esc did not cancel"
        )


if __name__ == "__main__":
    unittest.main()
