"""requires_build_output / skip_unless_built (scripts/qemu_test_framework.py),
no QEMU.

A test needing a build output -- a staged file, an image, the SDK -- skips when
it is absent on a developer's tree, which has simply not built it, and FAILS on
a prebuilt tree (WASMOS_TEST_PREBUILT=1), where everything the build produced
was handed over and an absent output means coverage silently lost.
"""

import os
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import qemu_test_framework as fw  # noqa: E402


def outcome(case_class):
    """'pass', 'skip' or 'fail' for running every test of case_class."""
    result = unittest.TestResult()
    unittest.defaultTestLoader.loadTestsFromTestCase(case_class).run(result)
    if result.errors or result.failures:
        return "fail"
    if result.skipped:
        return "skip"
    return "pass"


class BuildOutputGuard(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.present = os.path.join(self.tmp.name, "present")
        open(self.present, "w").close()
        self.absent = os.path.join(self.tmp.name, "absent")

    def tearDown(self):
        self.tmp.cleanup()

    def env(self, prebuilt):
        return mock.patch.dict(
            os.environ, {"WASMOS_TEST_PREBUILT": "1" if prebuilt else ""}
        )

    def decorated_method(self, path):
        class Case(unittest.TestCase):
            @fw.requires_build_output(path, reason="x")
            def test_it(self):
                pass

        return Case

    def decorated_class(self, path):
        @fw.requires_build_output(path, reason="x")
        class Case(unittest.TestCase):
            @classmethod
            def setUpClass(cls):
                pass

            def test_it(self):
                pass

        return Case

    def inline(self, path):
        class Case(unittest.TestCase):
            def test_it(self):
                fw.skip_unless_built(path, reason="x")

        return Case

    def test_present_output_runs_on_either_tree(self):
        for prebuilt in (False, True):
            with self.env(prebuilt):
                for make in (self.decorated_method, self.decorated_class, self.inline):
                    self.assertEqual(outcome(make(self.present)), "pass")

    def test_absent_output_skips_on_a_developer_tree(self):
        with self.env(False):
            for make in (self.decorated_method, self.decorated_class, self.inline):
                self.assertEqual(outcome(make(self.absent)), "skip")

    def test_absent_output_fails_on_a_prebuilt_tree(self):
        with self.env(True):
            for make in (self.decorated_method, self.decorated_class, self.inline):
                self.assertEqual(outcome(make(self.absent)), "fail")

    def test_empty_path_counts_as_absent(self):
        with self.env(True):
            self.assertEqual(outcome(self.inline("")), "fail")


if __name__ == "__main__":
    unittest.main()
