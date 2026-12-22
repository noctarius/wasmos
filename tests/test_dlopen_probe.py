"""A program that loads libraries while it runs (docs/architecture/41-dynamic-libraries.md, "dlopen").

examples/c/dlopen_probe is a position-independent main module in
/boot/examples. It dlopens /boot/examples/libdla.wlp, which needs libdlb.wlp:
dl_load answers that libdlb is missing, and dlopen loads it first from the
directory libdla was read from. libdla's constructor reads libdlb's data and
calls into the main module, so compute(1) = 2 * (2 * 10 + 1 + 1) = 44 only
when both libraries were linked into the running link set, each library's
constructor ran, and libdlb's ran first; "data two" only when libdla's
relocations ran.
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

from qemu_test_framework import QemuSession, build_config_enabled, default_config

# Calls into libdla through dlsym's function pointers, a call back into the
# main module through a pointer it hands libdla, libdla's relocated data, and
# its exported counter read through dlsym's data address.
LOADED_LINE = b"dlopen_probe: compute 44 apply 42 data two counter 1"
# dlopen by name of a library loaded by path gives the same handle; dlsym on
# libdla's handle finds libdlb's function (its NEEDED scope); RTLD_DEFAULT
# finds the main module's; dlclose drops only the handle.
LOOKUP_LINE = b"dlopen_probe: again 1 needed 10 default 8 close 0"
# A missing library, a package that is not a library, a library with an
# unresolved import, a symbol no module has and a symbol name longer than
# WASMOS_DL_SYMBOL_MAX each fail with their code; the library still works
# after them, and dlerror reports each failure once.
FAILURES_LINE = b"dlopen_probe: failures 1 1 1 1 1 after 46 cleared 1"
# Kernel log: a library dlopen loads instantiated from its package's AOT
# binary.
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


@unittest.skipUnless(
    build_config_enabled("WASMOS_WASM_RUNTIME_WARP")
    and build_config_enabled("WASMOS_PROBE_DLOPEN_PROBE"),
    "the tree does not run link sets or does not build dlopen_probe",
)
class DlopenProbeTest(unittest.TestCase):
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

    def _run_probe(self) -> None:
        start = self.session.send_command("dlopen_probe", timeout_s=60)
        for needle in (LOADED_LINE, LOOKUP_LINE, FAILURES_LINE, b"wamos> "):
            if not self.session.expect_from(start, needle, timeout_s=60):
                self.fail(
                    f"Expected output not found: {needle!r}\n--- tail ---\n{self.session.tail()}\n"
                )

    def test_a_program_loads_a_library_and_what_it_needs(self):
        self.session.send_command("cd /boot/examples", timeout_s=30)
        self._run_probe()

    def test_libraries_load_again_after_the_process_exits(self):
        # Each run appends members to its link set (member windows, call
        # stubs, table pages, package copies) and tears them down at exit; a
        # teardown that left a mapping or freed a frame still in use faults a
        # later run.
        self.session.send_command("cd /boot/examples", timeout_s=30)
        for _ in range(10):
            self._run_probe()

    @unittest.skipUnless(
        build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"),
        "the tree does not load AOT binaries of link sets",
    )
    def test_loaded_libraries_run_from_their_aot_binaries(self):
        self.session.send_command("cd /boot/examples", timeout_s=30)
        self._run_probe()
        log = self.session.syslog_tail(1 << 20)
        for member in ("libdla.wlp", "libdlb.wlp"):
            self.assertIn(
                AOT_MEMBER.format(member),
                log,
                f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
            )


if __name__ == "__main__":
    unittest.main()
