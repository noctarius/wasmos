#!/usr/bin/env python3
"""Run unittest tests and record every outcome in a JSON results file.

A drop-in for `python -m unittest` (named tests, or `discover -s DIR`): the
same loader, the same text output, the same exit status, plus a machine
readable record of each test for scripts/ci_test_report.py to read.

    unittest_results.py --results FILE [discover -s DIR | TEST ...]

The file holds one record per test:

    {"id": "tests.test_x.Case.test_y", "outcome": "failure",
     "seconds": 12.3, "flaky_issue": 424, "message": "..."}

`outcome` is one of success, failure, error, skipped, expected_failure,
unexpected_success. `flaky_issue` is the issue a test is marked with by
`qemu_test_framework.flaky(issue=N)` (on the method or its class), or null.
Errors outside a test -- a failing setUpClass or module import -- are recorded
under unittest's own id for them ("setUpClass (tests.test_x.Case)"), with the
class's marker if it has one.

The marker changes nothing about how a test runs; it is read here only.
"""

import argparse
import json
import os
import sys
import time
import traceback
import unittest

FLAKY_ATTR = "wasmos_flaky_issue"
# A failure's text is kept to its end, where the assertion and its message are.
MESSAGE_LIMIT = 4000


def _class_of_holder(test):
    """The test class an _ErrorHolder names ("setUpClass (mod.Class)"), or None."""
    desc = getattr(test, "description", "")
    if "(" not in desc or not desc.endswith(")"):
        return None
    dotted = desc[desc.index("(") + 1 : -1]
    module_name, _, class_name = dotted.rpartition(".")
    module = sys.modules.get(module_name)
    return getattr(module, class_name, None) if module else None


def _class_marker(cls):
    """The marker the class itself carries. A subclass does not inherit its
    base's marker: the subclass's tests are other tests, and an unmarked one
    that fails is broken, not flaky."""
    return vars(cls).get(FLAKY_ATTR) if isinstance(cls, type) else None


def flaky_issue(test):
    """The issue number `test` (or its own class) is marked flaky with, or
    None. A subtest carries its test's marker."""
    test = getattr(test, "test_case", test)
    if isinstance(test, unittest.TestCase):
        method = getattr(test, test._testMethodName, None)
        issue = getattr(method, FLAKY_ATTR, None)
        if issue is None:
            issue = _class_marker(type(test))
        return issue
    return _class_marker(_class_of_holder(test))


class RecordingResult(unittest.TextTestResult):
    """A TextTestResult that also keeps one record per test."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.records = []
        self._started = {}

    def stopTest(self, test):
        self._started.pop(test.id(), None)
        super().stopTest(test)

    def startTest(self, test):
        self._started[test.id()] = time.monotonic()
        super().startTest(test)

    def _record(self, test, outcome, err=None, reason=None):
        # A subtest is timed with the test it belongs to.
        started = self._started.get(getattr(test, "test_case", test).id())
        message = reason or ""
        if err is not None:
            message = "".join(traceback.format_exception(*err))[-MESSAGE_LIMIT:]
        self.records.append(
            {
                "id": test.id(),
                "outcome": outcome,
                "seconds": round(time.monotonic() - started, 3) if started else None,
                "flaky_issue": flaky_issue(test),
                "message": message,
            }
        )

    def addSuccess(self, test):
        super().addSuccess(test)
        self._record(test, "success")

    def addFailure(self, test, err):
        super().addFailure(test, err)
        self._record(test, "failure", err)

    def addError(self, test, err):
        super().addError(test, err)
        self._record(test, "error", err)

    def addSkip(self, test, reason):
        super().addSkip(test, reason)
        self._record(test, "skipped", reason=reason)

    def addExpectedFailure(self, test, err):
        super().addExpectedFailure(test, err)
        self._record(test, "expected_failure", err)

    def addUnexpectedSuccess(self, test):
        super().addUnexpectedSuccess(test)
        self._record(test, "unexpected_success")

    def addSubTest(self, test, subtest, err):
        super().addSubTest(test, subtest, err)
        if err is not None:
            failed = issubclass(err[0], test.failureException)
            self._record(subtest, "failure" if failed else "error", err)


def write_results(path, result):
    directory = os.path.dirname(os.path.abspath(path))
    os.makedirs(directory, exist_ok=True)
    with open(path, "w") as f:
        json.dump(
            {
                "version": 1,
                "tests_run": result.testsRun,
                "successful": result.wasSuccessful(),
                "tests": result.records,
            },
            f,
            indent=1,
        )
        f.write("\n")


def load(args):
    loader = unittest.TestLoader()
    if args and args[0] == "discover":
        ap = argparse.ArgumentParser(prog="discover")
        ap.add_argument("-s", "--start-directory", default=".")
        ap.add_argument("-p", "--pattern", default="test*.py")
        ap.add_argument("-t", "--top-level-directory", default=None)
        opts = ap.parse_args(args[1:])
        return loader.discover(
            opts.start_directory, opts.pattern, opts.top_level_directory
        )
    return loader.loadTestsFromNames(args)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--results", required=True, help="where to write the JSON results")
    args, rest = ap.parse_known_args(argv)
    # `python -m unittest` puts the working directory on sys.path; so does this.
    if "" not in sys.path and os.getcwd() not in sys.path:
        sys.path.insert(0, os.getcwd())
    suite = load(rest)
    runner = unittest.TextTestRunner(resultclass=RecordingResult)
    result = runner.run(suite)
    write_results(args.results, result)
    # As unittest.main: 5 when no test ran at all (and none was skipped).
    if result.testsRun == 0 and not result.skipped:
        return 5
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
