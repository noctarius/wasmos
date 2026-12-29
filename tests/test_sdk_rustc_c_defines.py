"""wasmos-rustc compiles a Rust module's own C sources with the caller's defines.

A Rust module may hand the driver extra .c files, which it compiles with the
SDK's clang and links into the module (docs/toolchain.md, "Rust"). A
`-D<name>[=<value>]` on the driver's command line is a define for those C
sources, as wasmos-zig takes it for its own.

It is a host-tools test: the C compile's verdict is the whole check, so it
needs no QEMU.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts.qemu_test_framework import (  # noqa: E402
    default_build_dir,
    requires_build_output,
)

BUILD_DIR = os.environ.get(
    "WASMOS_BUILD_DIR", default_build_dir(os.path.join(ROOT, "out", "default"))
)
WASMOS_RUSTC = os.path.abspath(
    os.path.join(BUILD_DIR, "wasmos-sdk", "bin", "wasmos-rustc")
)

APP_RS = """\
#![no_std]
#![no_main]

use core::panic::PanicInfo;
mod wasmos;

extern "C" {
    fn helper() -> i32;
}

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

fn main(_args: &[&str]) -> i32 {
    unsafe { helper() }
}
"""

# Compiles only when both defines arrive, with their values.
HELPER_C = """\
#if !defined(HELPER_ANSWER) || HELPER_ANSWER != 7
#error "HELPER_ANSWER=7 did not reach the C compile"
#endif
#ifndef HELPER_FLAG
#error "HELPER_FLAG did not reach the C compile"
#endif
int helper(void) { return HELPER_ANSWER; }
"""


@requires_build_output(
    WASMOS_RUSTC, reason="the SDK is not staged with Rust in this build directory"
)
class SdkRustcCDefinesTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="wasmos-rustc-defines-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        for name, text in (("app.rs", APP_RS), ("helper.c", HELPER_C)):
            with open(os.path.join(self.dir, name), "w", encoding="utf-8") as f:
                f.write(text)

    def _build(self, *args):
        return subprocess.run(
            [WASMOS_RUSTC, "--emit-wasm", *args, "-o", "t.wasm"],
            cwd=self.dir,
            capture_output=True,
            text=True,
            timeout=300,
        )

    def test_defines_reach_the_modules_c_sources(self):
        """Regression: #1208 -- wasmos-rustc dropped -D, so a module's own C
        source that needs a define could not be built."""
        run = self._build("app.rs", "helper.c", "-DHELPER_ANSWER=7", "-DHELPER_FLAG")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertTrue(os.path.isfile(os.path.join(self.dir, "t.wasm")))

    def test_a_define_given_before_the_sources_reaches_them(self):
        run = self._build("-DHELPER_FLAG", "-DHELPER_ANSWER=7", "app.rs", "helper.c")
        self.assertEqual(run.returncode, 0, run.stderr)

    def test_a_c_source_missing_its_define_does_not_build(self):
        run = self._build("app.rs", "helper.c", "-DHELPER_FLAG")
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("HELPER_ANSWER=7 did not reach the C compile", run.stderr)


if __name__ == "__main__":
    unittest.main()
