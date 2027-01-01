import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config

PROBE_OK = b"[test] big-probe ok"


class SpawnLargeModuleTest(unittest.TestCase):
    """A package larger than one transfer buffer spawns and runs.

    examples/c/big_probe is a tiny module padded with a 4.5 MiB custom section,
    so its signed package spans three 2 MiB transfer buffers. The signature
    covers every byte: the probe prints its marker only if the kernel received
    the whole package unaltered.

    Regression: 2026-12-01-spawn-read-truncated -- the process manager read a
    module with one FS_IPC_READ_PATH_REQ into one transfer buffer, and
    fs-manager reported the first 2 MiB of a longer file as a successful read.
    The truncated package failed to parse ("create failed rc=-1000"), so a
    package over 2 MiB -- Doom with AOT binaries for both architectures -- could
    not be started, and the error named nothing about its size.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        if not cls.session.settle():
            tail = cls.session.tail()
            cls.session.close()
            raise RuntimeError(
                f"system never went idle after boot\n--- tail ---\n{tail}\n"
            )

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_package_larger_than_a_transfer_buffer_runs(self) -> None:
        start = self.session.send_command(
            "spawn /examples/probes/bigprobe", timeout_s=60
        )
        self.assertTrue(
            self.session.expect_from(start, PROBE_OK, timeout_s=60),
            f"the large package did not run\n--- tail ---\n{self.session.tail()}",
        )


if __name__ == "__main__":
    unittest.main()
