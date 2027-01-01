"""libvector.wlp, 2D vector graphics from a Rust library (wasmos/libvector.h;
docs/architecture/41-dynamic-libraries.md).

src/libvector builds libvector.wlp from a Cargo crate that wraps vello_cpu
0.5.0 (crates.io; no std, libm, u8 pipeline, glyph runs) in a C API, staged in
/wasmos/system/lib and NEEDING libc.wlp. examples/c/libvector_probe is a
position-independent C main module linked against it (-lvector) that checks
the API's answers -- the size, path, gradient, font, text and range codes
(a canvas too large to allocate, geometry beyond WASMOS_VECTOR_MAX_COORD
before and under the transform), refused NULL and non-finite arguments, a refused call leaving the paint as it was,
the non-zero and even-odd rules, a 16-byte-aligned pixmap, text that outlives
its font -- each on a line of its own, then renders a 256x256 scene (a
gradient-filled circle, a translucent cubic shape, a round-joined and a
miter-joined stroke) and prints the FNV-1a checksum of its pixels.

The expected checksum is the host oracle: the same C source and crate built
natively for the host (LIBVECTOR_HOST; libvector_probe.c names the commands),
which renders the same bytes at fearless_simd's scalar level (feature
`fallback`) and at NEON. A match means WARP ran the renderer bit-exactly:
WARP compiles no WebAssembly SIMD, so the library renders at the scalar level.

The subject is a package a switch can leave out (WASMOS_LIB_VECTOR and the
probe's own switch); the tests skip only when the tree under test switched it
off. A tree whose toolchain cannot build the library fails to build instead
(cargo_wasm_module, scripts/buildgen/wasmos_rules.py).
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

from qemu_test_framework import (
    QemuSession,
    build_config_enabled,
    default_config,
    requires_package,
    system_tree_dir,
)
from wasm_inspect import parse_wasm, parse_wasmos_app

LIBVECTOR = "system/lib/libvector.wlp"
# Every check libvector_probe makes, in the order it prints them.
CHECKS = [
    "size-zero",
    "size-max",
    "size-bytes",
    "null-out",
    "null-canvas",
    "pixels-aligned",
    "no-point-line",
    "no-point-close",
    "non-finite",
    "negative-radius",
    "radius-range",
    "corner-range",
    "coordinate-range",
    "width-range",
    "transform-range",
    "join",
    "cap",
    "fill-rule",
    "gradient-one-stop",
    "gradient-descending",
    "gradient-beyond",
    "failed-call-keeps-paint",
    "nonzero-fills-centre",
    "even-odd-leaves-hole",
    "font-invalid",
    "font",
    "measure",
    "text-invalid",
    "text-outlives-font",
]
RESULT = re.compile(rb"libvector_probe: (\S+) (ok|FAIL[^\r\n]*)")
SUMMARY = re.compile(rb"libvector_probe: (\d+) passed (\d+) failed")
# The host oracle's line: the checksum, then the pixels at (128,128), (20,20),
# (200,60) and (60,200) as premultiplied RRGGBBAA.
ORACLE = b"libvector_probe: fnv1a 72b743be px ff980dff f0f0f0ff 202020ff 618dd0ff"
FRAMES = re.compile(rb"libvector_probe: frames (\d+) ticks (\d+) \((\d+) Hz\)")
# Kernel log: a member of a link set instantiated from its package's AOT
# binary (doc 41, "WARP: One Instance per Module").
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


@requires_package(LIBVECTOR, "/examples/probes/libvector_probe.wap")
class LibvectorTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        start = cls.session.send_command("cd /examples/probes", timeout_s=30)
        cls.session.expect_from(start, b"/examples/probes wamos>", timeout_s=30)

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _library(self):
        path = os.path.join(system_tree_dir(), *LIBVECTOR.split("/"))
        with open(path, "rb") as f:
            data = f.read()
        app = parse_wasmos_app(data)
        return parse_wasm(
            data[app["wasm_offset"] : app["wasm_offset"] + app["wasm_size"]]
        )

    def test_the_library_imports_only_the_link_set_and_the_allocator(self):
        # Fat LTO and hidden default visibility: Rust's core and alloc are
        # neither exported nor reached through GOT entries; the library
        # imports the link set's memory, table and base globals and libc.wlp's
        # allocator, and exports its C API and the loader's entry points.
        lib = self._library()
        self.assertEqual(lib["dylink"]["needed"], ["libc.wlp"])
        self.assertEqual(
            sorted(lib["imports"]),
            [
                ("env", "__indirect_function_table", "table"),
                ("env", "__memory_base", "global"),
                ("env", "__stack_pointer", "global"),
                ("env", "__table_base", "global"),
                ("env", "calloc", "func"),
                ("env", "free", "func"),
                ("env", "malloc", "func"),
                ("env", "memory", "memory"),
                ("env", "realloc", "func"),
            ],
        )
        exports = sorted(name for name, _, _ in lib["exports"])
        self.assertEqual(
            [e for e in exports if not e.startswith("wasmos_vector_")],
            ["__wasm_apply_data_relocs", "__wasm_call_ctors"],
        )

    def test_the_api_checks_pass_and_the_scene_matches_the_host_oracle(self):
        before = self.session.syslog_tail(1 << 20)
        start = self.session.send_command("libvector_probe", timeout_s=60)
        if not self.session.expect_from(start, SUMMARY, timeout_s=90):
            self.fail(
                f"libvector_probe printed no summary\n--- tail ---\n{self.session.tail()}"
            )
        results = RESULT.findall(self.session.buf, start)
        failed = [
            f"{name.decode()}: {verdict.decode()}"
            for name, verdict in results
            if verdict != b"ok"
        ]
        self.assertEqual(failed, [], "libvector checks failed")
        self.assertEqual(
            [name.decode() for name, _ in results],
            CHECKS,
            "the probe did not make every check",
        )
        if not self.session.expect_from(start, ORACLE, timeout_s=60):
            self.fail(f"Expected {ORACLE!r}\n--- tail ---\n{self.session.tail()}\n")
        if not self.session.expect_from(start, FRAMES, timeout_s=120):
            self.fail(f"No frame timing.\n{self.session.tail()}")
        frames, ticks, hz = (
            int(v) for v in FRAMES.search(self.session.buf[start:]).groups()
        )
        print(
            f"libvector_probe: {frames} frames in {ticks} ticks at {hz} Hz "
            f"= {1000.0 * ticks / hz / frames:.1f} ms/frame",
            file=sys.stderr,
        )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=30):
            self.fail(f"Prompt not found.\n{self.session.tail()}")
        if not build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            return
        log = self.session.syslog_tail(1 << 20)
        for member in ("libvector-probe", "libvector.wlp", "libc.wlp"):
            marker = AOT_MEMBER.format(member)
            self.assertGreater(
                log.count(marker),
                before.count(marker),
                f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
            )


if __name__ == "__main__":
    unittest.main()
