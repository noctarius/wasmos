"""How CI tells a broken test from a known flaky one, no QEMU.

scripts/unittest_results.py runs a suite and records each outcome with the
issue a test is marked flaky with (qemu_test_framework.flaky); then
scripts/ci_test_report.py turns the record into annotations and a verdict:
a marked test's failure is a warning on its issue and does not fail the run,
any other failure does, and so does a run that failed with nothing recorded.

The suite here is written to a temporary directory and run by the real
scripts, as CI runs them.
"""

import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
RESULTS_SCRIPT = os.path.join(ROOT, "scripts", "unittest_results.py")
REPORT_SCRIPT = os.path.join(ROOT, "scripts", "ci_test_report.py")

SUITE = """
import os, sys, unittest
sys.path.insert(0, {scripts!r})
from qemu_test_framework import flaky


class Plain(unittest.TestCase):
    def test_passes(self):
        pass

    def test_skips(self):
        self.skipTest("not here")

    def test_breaks(self):
        self.assertEqual(1, 2, "broken on purpose")

    @flaky(issue=424)
    def test_flakes(self):
        self.fail("lost a key")


class Sub(unittest.TestCase):
    @flaky(issue=424)
    def test_marked_subtests(self):
        for i in range(2):
            with self.subTest(i=i):
                self.assertEqual(i, 0)


@flaky(issue=7)
class MarkedBase(unittest.TestCase):
    def test_base_flake(self):
        self.fail("the base's own flake")


class UnmarkedChild(MarkedBase):
    def test_real_regression(self):
        self.fail("a real regression")


@flaky(issue=460)
class FlakyClass(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        raise RuntimeError("no prompt")

    def test_never_runs(self):
        pass
"""


def run(cmd, cwd, env=None):
    return subprocess.run(
        cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=120
    )


class ResultsAndReport(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        with open(os.path.join(self.dir, "test_sample.py"), "w") as f:
            f.write(
                textwrap.dedent(SUITE.format(scripts=os.path.join(ROOT, "scripts")))
            )
        self.results = os.path.join(self.dir, "results.json")

    def tearDown(self):
        self.tmp.cleanup()

    def record(self, *names):
        return run(
            [sys.executable, RESULTS_SCRIPT, "--results", self.results, *names],
            cwd=self.dir,
        )

    def report(self, outcome="failure", results=None):
        return run(
            [
                sys.executable,
                REPORT_SCRIPT,
                "--results",
                results or self.results,
                "--step-outcome",
                outcome,
                "--label",
                "sample",
            ],
            cwd=self.dir,
            env={
                **os.environ,
                "GITHUB_STEP_SUMMARY": os.path.join(self.dir, "summary.md"),
            },
        )

    def outcomes(self):
        with open(self.results) as f:
            return {
                r["id"]: (r["outcome"], r["flaky_issue"]) for r in json.load(f)["tests"]
            }

    def test_every_outcome_is_recorded_with_its_marker(self):
        ran = self.record("test_sample.Plain", "test_sample.FlakyClass")
        self.assertEqual(ran.returncode, 1, ran.stderr)
        # The runner's text output is unittest's own.
        self.assertIn("FAILED", ran.stderr)
        got = self.outcomes()
        self.assertEqual(got["test_sample.Plain.test_passes"], ("success", None))
        self.assertEqual(got["test_sample.Plain.test_skips"], ("skipped", None))
        self.assertEqual(got["test_sample.Plain.test_breaks"], ("failure", None))
        self.assertEqual(got["test_sample.Plain.test_flakes"], ("failure", 424))
        self.assertEqual(got["setUpClass (test_sample.FlakyClass)"], ("error", 460))

    def test_a_broken_test_fails_the_run_and_flaky_ones_warn(self):
        self.record("test_sample.Plain", "test_sample.FlakyClass")
        rep = self.report()
        self.assertEqual(rep.returncode, 1)
        errors = [
            line for line in rep.stdout.splitlines() if line.startswith("::error")
        ]
        warnings = [
            line for line in rep.stdout.splitlines() if line.startswith("::warning")
        ]
        self.assertEqual(len(errors), 1, rep.stdout)
        self.assertIn("test_breaks", errors[0])
        self.assertIn("broken on purpose", errors[0])
        self.assertIn("file=test_sample.py", errors[0])
        self.assertEqual(len(warnings), 2, rep.stdout)
        self.assertTrue(any("#424" in w and "test_flakes" in w for w in warnings))
        self.assertTrue(any("#460" in w and "FlakyClass" in w for w in warnings))
        with open(os.path.join(self.dir, "summary.md")) as f:
            summary = f.read()
        self.assertIn("test_breaks", summary)
        self.assertIn("#424", summary)

    def test_only_flaky_failures_pass_the_run(self):
        self.record("test_sample.Plain.test_passes", "test_sample.Plain.test_flakes")
        rep = self.report()
        self.assertEqual(rep.returncode, 0, rep.stdout)
        self.assertIn("::warning", rep.stdout)
        self.assertNotIn("::error", rep.stdout)

    def test_a_clean_run_passes(self):
        ran = self.record(
            "test_sample.Plain.test_passes", "test_sample.Plain.test_skips"
        )
        self.assertEqual(ran.returncode, 0, ran.stderr)
        rep = self.report(outcome="success")
        self.assertEqual(rep.returncode, 0)
        self.assertEqual(rep.stdout.strip(), "")

    def test_a_failed_step_with_nothing_recorded_fails(self):
        """The build or the harness broke: the results show no failure, but
        the step that ran the tests failed."""
        self.record("test_sample.Plain.test_passes")
        rep = self.report(outcome="failure")
        self.assertEqual(rep.returncode, 1)
        self.assertIn("no failing test recorded", rep.stdout)

    def test_a_class_marker_is_not_inherited(self):
        """Regression: #499 review -- a class marker was read through the MRO,
        so an unmarked subclass's real failure was reported as flaky (green)."""
        self.record("test_sample.MarkedBase", "test_sample.UnmarkedChild")
        got = self.outcomes()
        self.assertEqual(got["test_sample.MarkedBase.test_base_flake"], ("failure", 7))
        self.assertEqual(
            got["test_sample.UnmarkedChild.test_real_regression"], ("failure", None)
        )
        rep = self.report()
        self.assertEqual(rep.returncode, 1, rep.stdout)

    def test_a_subtest_of_a_marked_test_is_marked(self):
        """Regression: #499 review -- a subtest failure was looked up on the
        subtest object, which never carries the marker, so it was always red."""
        self.record("test_sample.Sub")
        failed = [
            (i, issue)
            for i, (outcome, issue) in self.outcomes().items()
            if outcome == "failure"
        ]
        self.assertEqual(len(failed), 1, failed)
        self.assertEqual(failed[0][1], 424)
        self.assertIn("test_marked_subtests", failed[0][0])
        rep = self.report()
        self.assertEqual(rep.returncode, 0, rep.stdout)
        self.assertIn("file=test_sample.py", rep.stdout)

    def test_a_run_of_no_tests_fails_as_unittest_does(self):
        """Regression: #499 review -- `python -m unittest` exits 5 when no
        test ran; the recording runner exited 0, so an empty battery was
        green."""
        os.mkdir(os.path.join(self.dir, "empty"))
        ran = run(
            [
                sys.executable,
                RESULTS_SCRIPT,
                "--results",
                self.results,
                "discover",
                "-s",
                "empty",
            ],
            cwd=self.dir,
        )
        self.assertEqual(ran.returncode, 5, ran.stderr)
        rep = self.report(outcome="failure")
        self.assertEqual(rep.returncode, 1, rep.stdout)

    def test_missing_results_fail(self):
        rep = self.report(
            outcome="success", results=os.path.join(self.dir, "none.json")
        )
        self.assertEqual(rep.returncode, 1)
        self.assertIn("no test results", rep.stdout)


if __name__ == "__main__":
    unittest.main()
