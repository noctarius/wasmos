"""A host call whose guest pointer the runtime refuses fails; the kernel lives.

The guest (examples/c/hostcall_refused) hands console_write a pointer past its
linear memory. What the guest sees is the one place the two runtimes differ by
contract (abi/hostcalls.yaml, "GUEST POINTERS"): under WARP the call answers
WASMOS_ERR_KERNEL_BAD_POINTER and the guest runs to its "done" line; under
wasm3 the range check traps the module, which is killed. Under both the kernel
keeps running, which the shell answering a command afterwards shows.

Regression: #416 -- under WARP the runtime refuses such a range by throwing,
and a ring-3 host call had no exception checkpoint armed, so the throw
panicked the kernel (uncaught_cpp_exception). Any guest could crash the system
with one bad pointer; a libui window whose resized surface could not be
committed did too, through the same probe in xfer_buffer_map's placement.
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

# The guest names the status it got: BAD_POINTER when it is
# WASMOS_ERR_KERNEL_BAD_POINTER, "unexpected" otherwise.
WRITE = re.compile(rb"\[test\] hostcall refused console_write: (-?\d+) (\w+)")
DONE = b"[test] hostcall refused done"
PANIC = b"KERNEL PANIC"
# wasm3's report of the module it killed for the out-of-range access.
WASM3_TRAP = b"[trap] out of bounds memory access"


class HostcallRefusedTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_bad_pointer_fails_without_a_panic(self):
        """WARP answers BAD_POINTER, wasm3 kills the guest; the kernel lives."""
        mark = self.session.mark()
        self.session.send("spawn /boot/examples/hostcall_refused")
        warp = build_config_enabled("WASMOS_WASM_RUNTIME_WARP")
        ended = self.session.expect_from(
            mark, DONE if warp else WASM3_TRAP, timeout_s=60
        )
        output = bytes(self.session.buf[mark:])
        self.assertNotIn(
            PANIC, output, f"the kernel panicked\n--- tail ---\n{self.session.tail()}\n"
        )
        self.assertTrue(
            ended,
            f"the guest neither finished (WARP) nor was killed (wasm3)\n"
            f"--- tail ---\n{self.session.tail()}\n",
        )
        if warp:
            wrote = WRITE.search(output)
            self.assertIsNotNone(wrote, "console_write's status is missing")
            self.assertEqual(
                wrote.group(2),
                b"BAD_POINTER",
                f"a pointer past linear memory was answered {int(wrote.group(1))}, "
                "not WASMOS_ERR_KERNEL_BAD_POINTER",
            )
        alive = self.session.send_command("echo still-here", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(alive, b"still-here", timeout_s=20),
            f"the system stopped answering\n--- tail ---\n{self.session.tail()}\n",
        )


if __name__ == "__main__":
    unittest.main()
