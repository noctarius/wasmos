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

        with open(self.path("sleeper"), encoding="utf-8") as f:
            sleeper = int(f.read().strip())
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            try:
                os.kill(sleeper, 0)
            except ProcessLookupError:
                return
            time.sleep(0.05)
        os.kill(sleeper, 9)
        self.fail("the step's child outlived the timeout")


if __name__ == "__main__":
    unittest.main()
