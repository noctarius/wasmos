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
    requires_arch,
    requires_package,
)

# The supervisor's account of how the touch device's unit ended (sv_log_end):
# a decline stops it, a failure restarts it. The keyboard and mouse units keep
# running, so they end neither way.
STOPPED = re.compile(rb"\[supervisor\] virtio_input@\S+ stopped \(exited, status 0\)")
RESTARTED = re.compile(rb"\[supervisor\] virtio_input@\S+ ended \([^)]*\); restart")


@requires_arch(
    "aarch64",
    reason="the virtio-input rule (PCI 0x1AF4:0x1052, RESTART=on-failure) is "
    "in the aarch64 rule set",
)
@requires_package("system/drivers/virtio_input.wap")
class VirtioInputDeclinedTest(unittest.TestCase):
    """virtio-input declines a device with absolute axes only, and a decline is
    not a failure.

    Regression: #576. Such a device (QEMU virtio-multitouch-pci: absolute axes
    and touch keys, no relative axes) is one virtio-input does not drive. The
    driver said so
    by returning DRIVER.DEVICE_UNSUPPORTED from initialize; once an entry's
    result became the exit status (#556) that read as a failure, and the
    supervisor restarted the unit (RESTART=on-failure) again and again. A
    decline is an exit 0 before READY (doc 16, rule 7): the driver runs once.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.extra_args = tuple(cfg.extra_args) + ("-device", "virtio-multitouch-pci")
        cls.session = QemuSession(cfg, timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_an_absolute_only_device_is_declined_once(self) -> None:
        self.assertTrue(
            self.session.await_output(b"stopped (exited, status 0)"),
            f"the touch device's virtio-input unit never stopped\n"
            f"--- tail ---\n{self.session.tail()}",
        )
        # The supervisor reports each end of a unit once (sv_log_end): as
        # "stopped", which it never restarts, or as "ended ...; restart". The
        # console answering a typed probe after the stop shows the guest still
        # running, with the account of that end in the buffer.
        self.assertTrue(
            self.session.settle(timeout_s=60),
            f"typed keys stopped reaching the shell after the decline\n"
            f"--- tail ---\n{self.session.tail()}",
        )
        buf = bytes(self.session.buf)
        self.assertRegex(
            buf,
            STOPPED,
            f"the touch device's unit did not stop with status 0\n"
            f"--- tail ---\n{self.session.tail()}",
        )
        restarts = RESTARTED.findall(buf)
        self.assertEqual(
            restarts,
            [],
            f"virtio-input's decline of the touch device was taken for a failure and "
            f"the unit restarted\n--- tail ---\n{self.session.tail()}",
        )


if __name__ == "__main__":
    unittest.main()
