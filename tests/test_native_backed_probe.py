"""A library whose functions are native code (docs/architecture/41-dynamic-libraries.md, "Native-Backed Libraries").

examples/c/native_probe is a position-independent main module that needs
libnbprobe.wlp from /boot/system/lib. The library's wasm module is a facade:
each function it exports calls native code the same package carries for the
running architecture, which the kernel maps into the process and binds to the
facade's imports. The native code runs on stacks of its own (fibers) and
reaches wasm code only by suspending: a callback returns to the facade, which
runs it and resumes the fiber.

The probe prints a value only native code computes for every property:
arguments of mixed width and a 64-bit result; a sort whose every comparison is
a callback into the main module; a recursion through wasm that occupies every
fiber, and its refusal one level deeper; native frames deeper than the ring-3
stack wasm code runs on, at an address inside the fiber region; a buffer the
main module allocated and never touched, written by native code; and blocks of
the library's heap the main module reads.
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

CALLS_LINE = b"native_probe: add 5000000041 sort 1 calls 1 status 0"
FIBERS_LINE = b"native_probe: reenter 4 exhausted 1 again 4"
STACK_LINE = re.compile(rb"native_probe: deep 1 stack 0x([0-9a-f]{16})")
MEMORY_LINE = b"native_probe: fill 1 strlen 12 heap 1 big 1"
DLOPEN_LINE = b"native_probe: dlopen add 7 sort 1"
# WARP_R3_FIBER_BASE and the end of the fiber region
# (src/kernel/include/warp_ring3.h): 32 libraries of 32 MiB each.
FIBER_BASE = 0x00A1_0000_0000
FIBER_LIMIT = FIBER_BASE + 32 * 0x200_0000
# Kernel log: a link-set member instantiated from its package's AOT binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


@unittest.skipUnless(
    build_config_enabled("WASMOS_WASM_RUNTIME_WARP")
    and build_config_enabled("WASMOS_PROBE_NATIVE_PROBE"),
    "the tree does not run link sets or does not build native_probe",
)
class NativeBackedProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.send_command("cd /boot/examples", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _expect(self, start: int, needle) -> "re.Match[bytes] | bool":
        found = self.session.expect_from(start, needle, timeout_s=60)
        if not found:
            self.fail(
                f"Expected output not found: {needle!r}\n--- tail ---\n{self.session.tail()}\n"
            )
        return found

    def _run_probe(self) -> None:
        start = self.session.send_command("native_probe", timeout_s=60)
        for needle in (CALLS_LINE, FIBERS_LINE, STACK_LINE, MEMORY_LINE, b"wamos> "):
            self._expect(start, needle)
        where = int(STACK_LINE.search(self.session.buf, start).group(1), 16)
        self.assertTrue(
            FIBER_BASE <= where < FIBER_LIMIT,
            f"native code ran at stack address {where:#x}, outside the fiber region",
        )

    def test_a_facade_calls_native_code_and_is_called_back(self):
        self._run_probe()

    def test_b_the_library_loads_again_after_the_process_exits(self):
        # Each run maps a payload image and fiber stacks and frees them at
        # exit; a teardown that left a mapping or freed a frame still in use
        # faults a later run.
        for _ in range(10):
            self._run_probe()

    @unittest.skipUnless(
        build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"),
        "the tree does not load AOT binaries of link sets",
    )
    def test_c_the_facade_runs_from_its_aot_binary(self):
        self._run_probe()
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            AOT_MEMBER.format("libnbprobe.wlp"),
            log,
            f"libnbprobe.wlp not from AOT\n--- kernel log ---\n{log[-4096:]}",
        )

    def test_d_dlopen_loads_a_native_backed_library_compiled_at_load(self):
        # libnbprobej.wlp carries no AOT binary: its facade is compiled when
        # dlopen loads it, and binds to the same kind of payload.
        for _ in range(3):
            start = self.session.send_command("native_probe dlopen", timeout_s=60)
            self._expect(start, DLOPEN_LINE)
            self._expect(start, b"wamos> ")
        log = self.session.syslog_tail(1 << 20)
        self.assertNotIn(AOT_MEMBER.format("libnbprobej.wlp"), log)

    def test_e_a_trap_in_a_callback_ends_only_the_process(self):
        start = self.session.send_command("native_probe trap", timeout_s=60)
        self._expect(start, b"native_probe: trapping in a callback")
        self._expect(start, b"wamos> ")
        self.assertNotIn(b"survived the trap", self.session.buf[start:])
        self._run_probe()

    def test_f_a_fiber_stack_overflow_ends_only_the_process(self):
        # The native recursion runs into the unmapped page below its fiber's
        # stack: a ring-3 fault, which ends the process and nothing else.
        start = self.session.send_command("native_probe overflow", timeout_s=60)
        self._expect(start, b"native_probe: overflowing a fiber stack")
        self._expect(start, b"wamos> ")
        self.assertNotIn(b"survived the overflow", self.session.buf[start:])
        self._run_probe()

    def test_g_a_forged_heap_pointer_ends_only_the_process(self):
        # The library's free list lives in linear memory, where wasm code can
        # rewrite it. A block outside the facade's linear memory, freed or
        # reached through a link, ends the process instead of becoming a
        # write by native code anywhere in the address space.
        for mode, banner, survived in (
            (
                "forge-free",
                b"native_probe: freeing a forged block",
                b"survived the forged block",
            ),
            (
                "forge-link",
                b"native_probe: following a forged link",
                b"survived the forged link",
            ),
        ):
            start = self.session.send_command(f"native_probe {mode}", timeout_s=60)
            self._expect(start, banner)
            self._expect(start, b"wamos> ")
            self.assertNotIn(survived, self.session.buf[start:], mode)
            self._run_probe()


if __name__ == "__main__":
    unittest.main()
