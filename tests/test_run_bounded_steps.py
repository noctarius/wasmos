"""The host unit gate's per-step bound, no QEMU.

scripts/run_bounded_steps.py runs run-kernel-unit-tests' steps (#167): in order,
stopping at the first failure, and killing a step -- with everything it
started -- once it outlives the bound, so a hang outside the C suites'
per-case watchdog still ends the gate, naming the step.

Each case writes a steps file to a temporary directory and runs the real
script on it, as the ninja target does.
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPT = os.path.join(ROOT, "scripts", "run_bounded_steps.py")


class RunBoundedStepsTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = self._tmp.name

    def tearDown(self):
        self._tmp.cleanup()

    def path(self, name):
        return os.path.join(self.dir, name)

    def run_steps(self, steps, timeout):
        with open(self.path("steps.json"), "w", encoding="utf-8") as f:
            json.dump(steps, f)
        start = time.monotonic()
        proc = subprocess.run(
            [sys.executable, SCRIPT, "--timeout", str(timeout), "steps.json"],
            cwd=self.dir,
            capture_output=True,
            text=True,
            timeout=60,
        )
        return proc, time.monotonic() - start

    def test_steps_run_in_order_and_pass(self):
        steps = [["sh", "-c", f"echo {n} >> order"] for n in ("a", "b", "c")]
        proc, _ = self.run_steps(steps, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(self.path("order"), encoding="utf-8") as f:
            self.assertEqual(f.read().split(), ["a", "b", "c"])

    def test_a_failing_step_stops_the_run_with_its_status(self):
        steps = [
            ["sh", "-c", "exit 3"],
            ["sh", "-c", "touch after"],
        ]
        proc, _ = self.run_steps(steps, timeout=30)
        self.assertEqual(proc.returncode, 3)
        self.assertIn("FAILED (status 3): sh -c 'exit 3'", proc.stdout)
        self.assertFalse(os.path.exists(self.path("after")), "a later step ran")

    def test_a_hanging_step_is_killed_with_its_children_and_named(self):
        # The step backgrounds a sleeper and waits on it: killing only the
        # step's own pid would leave the sleeper running.
        steps = [
            ["sh", "-c", "sleep 300 & echo $! > sleeper; wait"],
            ["sh", "-c", "touch after"],
        ]
        proc, elapsed = self.run_steps(steps, timeout=1)
        self.assertEqual(proc.returncode, 124, proc.stdout + proc.stderr)
        self.assertIn("TIMEOUT after 1 s: sh -c", proc.stdout)
        self.assertIn("sleep 300", proc.stdout)
        self.assertLess(elapsed, 30, "the bound did not end the step")
        self.assertFalse(os.path.exists(self.path("after")), "a later step ran")

        self.assert_sleeper_dies("the step's child outlived the timeout")

    def write_steps(self, steps):
        with open(self.path("steps.json"), "w", encoding="utf-8") as f:
            json.dump(steps, f)

    def wait_for_file(self, name, seconds=10):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if os.path.exists(self.path(name)) and os.path.getsize(self.path(name)):
                return
            time.sleep(0.05)
        self.fail(f"{name} never appeared")

    def assert_sleeper_dies(self, message):
        """The pid in ./sleeper must be gone within 5 s; kill it and fail if not."""
        self.wait_for_file("sleeper")
        with open(self.path("sleeper"), encoding="utf-8") as f:
            sleeper = int(f.read().strip())
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            try:
                os.kill(sleeper, 0)
            except ProcessLookupError:
                return
            time.sleep(0.05)
        os.kill(sleeper, signal.SIGKILL)
        self.fail(message)

    # Regression: #167 (PR #963 review) -- the step leads its own session, so a
    # SIGTERM or SIGHUP to the gate (a closed terminal, a cancelled job) killed
    # only the driver and left a hung step running, reparented to init.
    def test_sigterm_to_the_driver_kills_the_running_step(self):
        self.write_steps([["sh", "-c", "sleep 300 & echo $! > sleeper; wait"]])
        # Output goes to a file, not a pipe: a surviving step would hold a pipe
        # open and turn the failure into a read that never ends.
        with open(self.path("driver.out"), "w", encoding="utf-8") as log:
            driver = subprocess.Popen(
                [sys.executable, SCRIPT, "--timeout", "120", "steps.json"],
                cwd=self.dir,
                stdout=log,
            )
        try:
            self.wait_for_file("sleeper")
            driver.send_signal(signal.SIGTERM)
            driver.wait(timeout=30)
        finally:
            if driver.poll() is None:
                driver.kill()
                driver.wait()
        with open(self.path("driver.out"), encoding="utf-8") as f:
            out = f.read()
        self.assertEqual(driver.returncode, 128 + signal.SIGTERM, out)
        self.assertIn("interrupted: sh -c", out)
        self.assert_sleeper_dies("the step outlived the driver's SIGTERM")

    # Regression: #167 (PR #963 review) -- a step that exits leaving a child in
    # its group (a forked worker never reaped) left that child running after
    # the gate moved on or ended.
    def test_what_a_finished_step_leaves_behind_is_killed(self):
        proc, _ = self.run_steps(
            [["sh", "-c", "sleep 300 > /dev/null 2>&1 & echo $! > sleeper"]], timeout=30
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assert_sleeper_dies("a finished step's child kept running")


if __name__ == "__main__":
    unittest.main()
