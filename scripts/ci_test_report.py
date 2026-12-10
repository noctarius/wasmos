#!/usr/bin/env python3
"""Report a test run from its results file (scripts/unittest_results.py) and
decide whether it failed.

    ci_test_report.py --results FILE --step-outcome OUTCOME [--label TEXT]

Each failing test is reported as a GitHub Actions annotation:

- a test marked flaky (`qemu_test_framework.flaky(issue=N)`) as a WARNING
  naming its issue: a known flake, shown yellow, not failing the job;
- any other as an ERROR: a broken test, failing the job.

The exit status is the run's verdict: 1 when any unmarked test failed, when the
results file is missing or unreadable, or when the run itself failed
(`--step-outcome failure`) with no failing test recorded -- the build, the
harness or the runner broke, which the results cannot speak for. Otherwise 0.
`--step-outcome` is the outcome of the step that ran the tests.

With GITHUB_STEP_SUMMARY set, a table of the failures goes into the job's
summary. Outside GitHub Actions the annotations are plain lines on stdout.
"""

import argparse
import json
import os
import sys

FAILED = ("failure", "error", "unexpected_success")


def test_file(test_id):
    """The source file of a test id ("tests.test_x.Case.method" -> tests/test_x.py),
    or None for an id that names no module of ours."""
    if test_id.startswith(
        ("setUpClass (", "tearDownClass (", "setUpModule (", "tearDownModule (")
    ):
        test_id = test_id[test_id.index("(") + 1 : -1]
    elif " (" in test_id:  # a subtest: "tests.test_x.Case.method (i=1)"
        test_id = test_id[: test_id.index(" (")]
    parts = test_id.split(".")
    for n in range(len(parts), 0, -1):
        path = os.path.join(*parts[:n]) + ".py"
        if os.path.isfile(path):
            return path
    return None


def first_line(message):
    """The assertion line of a traceback: its last non-empty line."""
    lines = [line for line in message.strip().splitlines() if line.strip()]
    return lines[-1].strip() if lines else ""


def escape(text):
    """A workflow-command message: %, CR and LF escaped as the runner expects."""
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def escape_property(text):
    """A workflow-command property value (file=, title=): also : and , which
    would end it."""
    return escape(text).replace(":", "%3A").replace(",", "%2C")


def annotate(level, record, title):
    where = test_file(record["id"])
    props = f"title={escape_property(title)}"
    if where:
        props = f"file={escape_property(where)}," + props
    body = f"{record['id']}: {first_line(record.get('message', ''))}"
    print(f"::{level} {props}::{escape(body)}")


def summarize(label, flaky, broken, total):
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    if not path:
        return
    lines = [f"### Tests: {label}", ""]
    if not flaky and not broken:
        lines.append(f"All {total} tests passed or were skipped.")
    else:
        lines += ["| Result | Test | Issue |", "|---|---|---|"]
        for r in broken:
            lines.append(f"| :x: broken | `{r['id']}` | |")
        for r in flaky:
            lines.append(f"| :warning: flaky | `{r['id']}` | #{r['flaky_issue']} |")
    with open(path, "a") as f:
        f.write("\n".join(lines) + "\n\n")


def report(results_path, step_outcome, label):
    try:
        with open(results_path) as f:
            results = json.load(f)
        records = results["tests"]
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print(
            f"::error title={escape_property('no test results')}::{escape(f'{label}: {results_path}: {exc}')}"
        )
        return 1
    failed = [r for r in records if r.get("outcome") in FAILED]
    flaky = [r for r in failed if r.get("flaky_issue")]
    broken = [r for r in failed if not r.get("flaky_issue")]
    for r in flaky:
        annotate("warning", r, f"flaky (#{r['flaky_issue']}): {label}")
    for r in broken:
        annotate("error", r, f"broken: {label}")
    summarize(label, flaky, broken, len(records))
    if broken:
        return 1
    # The run failed with nothing to show for it: the build, the harness or the
    # runner broke, or no test ran. The results' own verdict is checked too,
    # so this does not rest on --step-outcome alone.
    if (step_outcome == "failure" or results.get("successful") is False) and not failed:
        print(
            f"::error title={escape_property('run failed')}::"
            + escape(
                f"{label}: the test step failed with no failing test recorded (build, harness or runner, or no test ran)"
            )
        )
        return 1
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--results", required=True)
    ap.add_argument(
        "--step-outcome",
        default="success",
        choices=["success", "failure", "cancelled", "skipped"],
    )
    ap.add_argument("--label", default="tests")
    args = ap.parse_args(argv)
    return report(args.results, args.step_outcome, args.label)


if __name__ == "__main__":
    sys.exit(main())
