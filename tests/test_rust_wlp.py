"""A library written in Rust, loaded at spawn (docs/architecture/41-dynamic-libraries.md).

examples/rust/rust_wlp builds librustwlp.wlp from a Cargo crate
(cargo_wasm_module, scripts/buildgen/wasmos_rules.py: -Zbuild-std rebuilds
core and alloc position-independent, wasm-ld links it -shared), staged in
/examples/lib and NEEDING libc.wlp, and two C main
modules from one source that name it: rust_wlp_probe, a fixed-layout main
module whose manifest names the library, and rust_wlp_pie, a position-
independent main module linked against it. Their lines read as expected only
when the library was found and loaded, its constructor ran before the
program's entry ("compute 82 82"), its data persists between calls ("calls
2"), function pointers cross the instances both ways through the link set's
table ("pointers 7 10 52 54"), its global allocator over libc.wlp's malloc
grows and frees a Vec<u64> ("vec 100385"), core::fmt formats integers,
hexadecimal, padding and a float through a trait object ("fmt ..."), and
boxes aligned to 16 bytes (malloc's own alignment) and to 64 bytes (an
over-sized block) land on their alignment ("aligned 3").

The subject is a package its switch can leave out (WASMOS_PROBE_RUST_WLP); the
tests skip only then. A tree whose toolchain cannot build the library fails
to build instead.
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    build_config_enabled,
    default_config,
    examples_tree_dir,
    requires_package,
)
from wasm_inspect import parse_wasm, parse_wasmos_app

# The tail of every line, after "<module>: " (examples/rust/rust_wlp/
# rust_wlp_probe.c): 12345 / 7 = 1763.571 to three places.
LINES = [
    b"compute 82 82 calls 2",
    b"pointers 7 10 52 54",
    b"vec 100385",
    b"fmt 12345 0x3039 [  345] 1763.571 len 29",
    b"aligned 3",
]
# Kernel log: a member of a link set instantiated from its package's AOT
# binary (doc 41, "WARP: One Instance per Module").
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


@requires_package(
    "/examples/lib/librustwlp.wlp",
    "/examples/probes/rust_wlp_probe.wap",
    "/examples/probes/rust_wlp_pie.wap",
)
class RustLibraryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _runs(self, command: str, package: str) -> None:
        # The session's kernel log is shared by the tests of the class: each
        # member must log one more AOT line than before this run.
        before = self.session.syslog_tail(1 << 20)
        start = self.session.send_command("cd /examples/probes", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(start, b"/examples/probes wamos>", timeout_s=30)
        )
        start = self.session.send_command(command, timeout_s=30)
        for tail in LINES:
            needle = command.encode() + b": " + tail
            if not self.session.expect_from(start, needle, timeout_s=30):
                self.fail(
                    f"Expected output not found for '{command}': {needle!r}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=30):
            self.fail(f"Prompt not found after '{command}'.\n{self.session.tail()}")
        if not build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            return
        log = self.session.syslog_tail(1 << 20)
        for member in (package, "librustwlp.wlp", "libc.wlp"):
            marker = AOT_MEMBER.format(member)
            self.assertGreater(
                log.count(marker),
                before.count(marker),
                f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
            )

    def test_the_library_exports_only_its_c_functions(self):
        # Fat LTO and hidden default visibility: core's and alloc's symbols
        # are neither exported nor imported through GOT entries, and the
        # library imports only the link set's memory, table and base globals,
        # libc.wlp's allocator and the main module's callback.
        path = os.path.join(examples_tree_dir(), "lib", "librustwlp.wlp")
        with open(path, "rb") as f:
            data = f.read()
        app = parse_wasmos_app(data)
        lib = parse_wasm(
            data[app["wasm_offset"] : app["wasm_offset"] + app["wasm_size"]]
        )
        self.assertEqual(lib["dylink"]["needed"], ["libc.wlp"])
        self.assertEqual(
            sorted(lib["func_imports"]),
            [
                ("env", "free"),
                ("env", "malloc"),
                ("env", "realloc"),
                ("env", "rust_wlp_scale"),
            ],
        )
        exports = sorted(name for name, _, _ in lib["exports"])
        self.assertEqual(
            exports,
            [
                "__wasm_apply_data_relocs",
                "__wasm_call_ctors",
                "rustwlp_aligned",
                "rustwlp_apply",
                "rustwlp_calls",
                "rustwlp_compute",
                "rustwlp_format",
                "rustwlp_local",
                "rustwlp_squares",
            ],
        )

    def test_a_fixed_layout_program_runs_with_the_rust_library(self):
        self._runs("rust_wlp_probe", "rust-wlp-probe")

    def test_a_position_independent_program_runs_with_the_rust_library(self):
        self._runs("rust_wlp_pie", "rust-wlp-pie")


if __name__ == "__main__":
    unittest.main()
