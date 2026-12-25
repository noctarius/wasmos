"""build_config_enabled / build_config_disabled (scripts/qemu_test_framework.py),
no QEMU.

They answer from the .config of the tree under test: WASMOS_KERNEL's
directory, as every run target sets it. A tree without a .config was not
produced by ./configure and holds no answer, so they refuse it, naming the
missing file, instead of reading every option as off.

Regression: #976 -- a WARP tree copied without its .config read as not WARP,
and its tests waited for output only wasm3 prints.
"""

import os
import re
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import qemu_test_framework as fw  # noqa: E402


class BuildConfig(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.tree = self.tmp.name
        kernel = os.path.join(self.tree, "kernel.elf")
        self.env = mock.patch.dict(os.environ, {"WASMOS_KERNEL": kernel})
        self.env.start()

    def tearDown(self):
        self.env.stop()
        self.tmp.cleanup()

    def write_config(self, text):
        with open(os.path.join(self.tree, ".config"), "w", encoding="utf-8") as fh:
            fh.write(text)

    def test_a_configured_tree_answers_from_its_config(self):
        self.write_config(
            "CONFIG_WASMOS_ON=y\n"
            "# CONFIG_WASMOS_OFF is not set\n"
            "CONFIG_WASMOS_NO=n\n"
        )
        self.assertTrue(fw.build_config_enabled("WASMOS_ON"))
        self.assertFalse(fw.build_config_enabled("WASMOS_OFF"))
        self.assertFalse(fw.build_config_enabled("WASMOS_UNNAMED"))
        self.assertTrue(fw.build_config_disabled("WASMOS_OFF"))
        self.assertTrue(fw.build_config_disabled("WASMOS_NO"))
        self.assertFalse(fw.build_config_disabled("WASMOS_ON"))
        self.assertFalse(fw.build_config_disabled("WASMOS_UNNAMED"))

    def test_a_tree_without_a_config_is_refused_by_name(self):
        missing = os.path.join(self.tree, ".config")
        for helper in (fw.build_config_enabled, fw.build_config_disabled):
            with self.subTest(helper=helper.__name__):
                with self.assertRaisesRegex(RuntimeError, re.escape(missing)):
                    helper("WASMOS_WASM_RUNTIME_WARP")

    def test_requires_option_refuses_a_tree_without_a_config(self):
        with self.assertRaisesRegex(RuntimeError, "\\.config"):
            fw.requires_option("WASMOS_BOOT_SELFTESTS")


if __name__ == "__main__":
    unittest.main()
