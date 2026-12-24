#!/usr/bin/env python3
"""Run a list of commands in order, each under a wall-clock bound.

    run_bounded_steps.py --timeout SECONDS STEPS.json

STEPS.json holds a JSON array of argv arrays. Each runs from the current
directory with the inherited environment and terminal output; the first that
fails stops the run. A step still running after SECONDS is killed together
with every process it started, and the run fails naming it.

This is the backstop of the host unit gate (`run-kernel-unit-tests`, written by
tests/unit/BUILD.py). The C suites bound each case themselves and name the case
that hangs (tests/unit/test_shuffle.h); this bound covers everything else -- a
suite without that runner, a Zig/Rust/Go/AssemblyScript step, a compile -- so a
hang anywhere ends the gate with the step's command line instead of stalling it.

Exit status: 0 when every step succeeds; a failing step's own status (1 when
it died on a signal); 124 when a step timed out, coreutils timeout(1)'s status;
130 on Ctrl-C.
"""

import argparse
import json
import os
import shlex
import signal
import subprocess
import sys

TIMEOUT_EXIT_STATUS = 124


def _kill_group(proc):
    """SIGKILL the step's process group: the step and whatever it spawned."""
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait()


def run_step(argv, timeout):
    """Run one step; return its exit status, or None when it timed out.

    The step leads its own session, so the kill on timeout reaches its
    children too. A session of its own also takes it out of the terminal's
    foreground group, so Ctrl-C arrives here only and is passed on as a kill.
    """
    proc = subprocess.Popen(argv, start_new_session=True)
    try:
        return proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        _kill_group(proc)
        return None
    except KeyboardInterrupt:
        _kill_group(proc)
        raise


def main(args=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--timeout", type=float, required=True, help="seconds allowed per step"
    )
    parser.add_argument("steps", help="JSON file: an array of argv arrays")
    opts = parser.parse_args(args)

    with open(opts.steps, "r", encoding="utf-8") as f:
        steps = json.load(f)

    for argv in steps:
        argv = [str(a) for a in argv]
        command = shlex.join(argv)
        try:
            status = run_step(argv, opts.timeout)
        except KeyboardInterrupt:
            print(f"run_bounded_steps: interrupted: {command}", flush=True)
            return 130
        if status is None:
            print(
                f"run_bounded_steps: TIMEOUT after {opts.timeout:g} s: {command}",
                flush=True,
            )
            return TIMEOUT_EXIT_STATUS
        if status != 0:
            print(f"run_bounded_steps: FAILED (status {status}): {command}", flush=True)
            return status if status > 0 else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
