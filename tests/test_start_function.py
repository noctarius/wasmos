"""A module's wasm start function is guest code: a trap in it ends its process.

The start function is the module's own bytecode, run before its entry; nothing
restricts it to the `__wasm_init_memory` a toolchain emits. Under WARP it runs
in ring 3 like every other guest call, under wasm3 in the interpreter before the
first export call, so `unreachable`, an integer division by zero and unbounded
recursion there each end the process with the start failure as its exit status,
and the system goes on answering: the shell, `ps`, and a module whose start
function returns, whose entry sees what it stored.

The fixtures (examples/c/startfn_probe) are one C module whose start section
is set after the link (scripts/wasm_set_start.py) to each of its exports; the
`startfn_pie_*` package is the position-independent build, which starts as a
dylink.0 link set.

Regression: #841 -- WARP ran a module's start function in ring 0 / EL1 with
the module's page-table root loaded and no stack fence, and left that root
loaded when the start function threw: unbounded recursion overran the kernel
stack, and a trap left the CPU on page tables the process teardown then freed.
"""

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, build_config_enabled, default_config

# WASMOS_ERR_MAKE(domain, code) is -((domain << 16) | code) (abi/errors.yaml).
# app_entry (43).START_FUNCTION (3): a single module's start function trapped.
START_FUNCTION = -((43 << 16) | 3)
# dl (40).INSTANTIATE (9): a link-set module's initialisation trapped.
DL_INSTANTIATE = -((40 << 16) | 9)
# The exit status of a process its user-exception handler ended (a CPU
# exception in ring 3, PROC_EXIT_REASON_FAULTED; doc 31, section 6.3).
USER_FAULT = -11

STATUS = re.compile(rb"status=(-?[0-9]+)\.")
OK_MARKER = b"[startfn] entry ran, start stored 841"


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_STARTFN_PROBE"),
    "the tree does not build startfn_probe",
)
class StartFunctionTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = QemuSession(default_config(), timeout_s=240, echo=True)
        cls.session.start()
        cls.session.require_prompt(timeout_s=180)

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run(self, program: str) -> int:
        """Runs `program` from the shell; returns its exit status."""
        assert self.session is not None
        start = self.session.send_command(program, timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=60),
            f"the shell did not come back after {program}: the system stopped "
            f"answering\n--- tail ---\n{self.session.tail()}",
        )
        start = self.session.send_command("echo status=${?}.", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, STATUS, timeout_s=30),
            f"no exit status after {program}\n--- tail ---\n{self.session.tail()}",
        )
        found = STATUS.search(bytes(self.session.buf[start:]))
        assert found is not None
        return int(found.group(1))

    def _assert_alive(self, after: str) -> None:
        assert self.session is not None
        start = self.session.send_command("ps", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"ps did not answer after {after}\n--- tail ---\n{self.session.tail()}",
        )
        start = self.session.send_command("startfn_probe_ok", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(start, OK_MARKER, timeout_s=60),
            f"a second module did not run after {after}\n--- tail ---\n"
            f"{self.session.tail()}",
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after the second module\n--- tail ---\n{self.session.tail()}",
        )

    def _assert_start_trap_ends_process(self, program: str, *expected: int) -> None:
        status = self._run(program)
        self.assertIn(
            status,
            expected,
            f"{program}: the process did not end with the start failure",
        )
        self._assert_alive(program)

    def test_a_start_function_that_returns_runs_before_the_entry(self) -> None:
        status = self._run("startfn_probe_ok")
        self.assertEqual(status, 0)
        assert self.session is not None
        self.assertIn(OK_MARKER, bytes(self.session.buf))

    def test_unreachable_in_the_start_function(self) -> None:
        self._assert_start_trap_ends_process(
            "startfn_probe_unreachable", START_FUNCTION
        )

    def test_division_by_zero_in_the_start_function(self) -> None:
        # WARP's aarch64 code checks the divisor and traps; its x86_64 code leaves
        # the check to the CPU, whose #DE in ring 3 is a user exception.
        self._assert_start_trap_ends_process(
            "startfn_probe_divide", START_FUNCTION, USER_FAULT
        )

    def test_unbounded_recursion_in_the_start_function(self) -> None:
        self._assert_start_trap_ends_process("startfn_probe_recurse", START_FUNCTION)

    @unittest.skipUnless(
        build_config_enabled("WASMOS_WASM_RUNTIME_WARP"),
        "the tree does not run link sets",
    )
    def test_unreachable_in_a_link_set_start_function(self) -> None:
        self._assert_start_trap_ends_process("startfn_pie_unreachable", DL_INSTANTIATE)


if __name__ == "__main__":
    unittest.main()
