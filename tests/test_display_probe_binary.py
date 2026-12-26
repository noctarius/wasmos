#!/usr/bin/env python3
"""The UI smoke asks the guest's own QEMU which displays it has.

`scripts/qemu_ui_test.py` picks a display backend by running
`<qemu> -display help` before it boots. That probe must ask the binary the
session will boot -- WASMOS_QEMU, else qemu-system-<guest arch> -- or an
aarch64 run picks its display from an x86_64 binary that may not be installed,
or may have been built with other backends. (The pointer tests boot with
`display = "none"` and probe nothing.)

Host-only: `subprocess.run` is replaced, so nothing is executed.

Regression: 2026-11-29-ui-probe-x86-binary -- the three probes hardcoded
qemu-system-x86_64, so on an aarch64 tree they reported the displays of a
binary the session never ran.
"""

import os
import subprocess
import sys
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
for path in (ROOT, SCRIPTS):
    if path not in sys.path:
        sys.path.insert(0, path)

import qemu_ui_test  # noqa: E402

PROBES = {
    "qemu_ui_test._available_display_backends": qemu_ui_test._available_display_backends,
}


def _binary_asked(probe, env):
    asked = []

    def fake_run(argv, *args, **kwargs):
        asked.append(argv[0])
        return subprocess.CompletedProcess(argv, 0, stdout="", stderr="")

    with mock.patch.dict(os.environ, env, clear=False), mock.patch(
        "subprocess.run", side_effect=fake_run
    ):
        probe()
    return asked


class DisplayProbeBinaryTest(unittest.TestCase):
    def setUp(self):
        self._saved = os.environ.pop("WASMOS_QEMU", None)

    def tearDown(self):
        if self._saved is not None:
            os.environ["WASMOS_QEMU"] = self._saved

    def test_an_aarch64_run_asks_the_aarch64_binary(self):
        env = {"WASMOS_ARCH": "aarch64"}
        for name, probe in PROBES.items():
            with self.subTest(probe=name):
                self.assertEqual(_binary_asked(probe, env), ["qemu-system-aarch64"])

    def test_wasmos_qemu_names_the_binary(self):
        env = {
            "WASMOS_ARCH": "aarch64",
            "WASMOS_QEMU": "/opt/qemu/bin/qemu-system-aarch64",
        }
        for name, probe in PROBES.items():
            with self.subTest(probe=name):
                self.assertEqual(
                    _binary_asked(probe, env), ["/opt/qemu/bin/qemu-system-aarch64"]
                )


if __name__ == "__main__":
    unittest.main()
