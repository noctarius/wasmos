"""The SDK drivers' guard against compiling the service runtime twice.

A module whose link set loads libc.wlp takes the service runtime from it, and
wasmos-clang refuses a runtime source handed to it as well
(docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages"): a
second copy in the module would keep state libc.wlp never sees. The guard names
the runtime's sources by their place in the tree. A module's own file that only
shares a basename with one of them is the module's code and links.

It is a host-tools test: the driver's verdict is the whole check, so it needs
no QEMU.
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
WASMOS_CLANG = os.path.abspath(
    os.path.join(BUILD_DIR, "wasmos-sdk", "bin", "wasmos-clang")
)

REFUSAL = "the module must not compile it as well"


@requires_build_output(
    WASMOS_CLANG, reason="the SDK is not staged in this build directory"
)
class SdkRuntimeSourceGuardTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="wasmos-guard-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self._write(
            "main.c", "int helper(void);\nint main(void) { return helper(); }\n"
        )

    def _write(self, name, text):
        path = os.path.join(self.dir, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return path

    def _link_pie(self, *sources):
        return subprocess.run(
            [WASMOS_CLANG, "-pie", "main.c", *sources, "-o", "t.wap"],
            cwd=self.dir,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_a_module_source_named_like_a_runtime_source_links(self):
        """Regression: #1136 -- the guard matched basenames, so a -pie
        module's own svc_watch.c or coroutines_core.c was refused."""
        for name in (
            "svc_watch.c",
            "sysfs_owner.c",
            "event_loop.c",
            "coroutines_core.c",
            "ipc_future_wasm.c",
        ):
            with self.subTest(source=name):
                self._write(name, "int helper(void) { return 0; }\n")
                run = self._link_pie(name)
                self.assertNotIn(REFUSAL, run.stderr)
                self.assertEqual(run.returncode, 0, run.stderr)
                os.remove(os.path.join(self.dir, name))

    def test_the_runtime_sources_are_refused(self):
        for rel in (
            "src/shared/libsys/svc_watch.c",
            "src/shared/libsys/sysfs_owner.c",
            "src/shared/libsys/event_loop.c",
            "src/shared/coroutines/coroutines_core.c",
            "src/shared/coroutines/coroutines_wasm.c",
            "src/libsys/wasm/ipc_future_wasm.c",
            "src/libsys/wasm/service_runtime_wasm.c",
        ):
            with self.subTest(source=rel):
                run = self._link_pie(os.path.join(ROOT, rel))
                self.assertNotEqual(run.returncode, 0)
                self.assertIn(REFUSAL, run.stderr)


if __name__ == "__main__":
    unittest.main()
