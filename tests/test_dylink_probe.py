"""A program that loads a library at spawn (docs/architecture/41-dynamic-libraries.md).

examples/c/dylink_probe is a fixed-layout main module (`dylink_probe.wap`, in
/examples/probes) whose NEEDED list names `libdlprobe.wlp`, staged in
/examples/lib, the search's directory after /wasmos/system/lib and /user/lib
(doc 41, "Naming and Search"). The process manager reads the library before the child
exists ("Loading at Spawn"); under WARP the two modules run as one instance
each over one linear memory ("WARP: One Instance per Module"). The library's
constructor calls back into the main module (dylink_probe_scale(20) = 40) and
each dlprobe_compute(1) returns dylink_probe_scale(40 + 1), so the line reads
"82 82" only when: the library was found and loaded, its constructor ran
before the program's entry, calls cross the instances in both directions, and
the library's data (g_base, kept in the shared memory) persists between calls.
"""

import os
import sys
import tomllib
import unittest
from dataclasses import replace

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import (
    QemuSession,
    build_config_enabled,
    default_build_dir,
    default_config,
    examples_tree_dir,
    system_tree_dir,
)
from wasm_inspect import parse_wasm, parse_wasmos_app

PROBE_LINE = b"dylink_probe: 82 82"
# Calls through the link set's shared funcref table: the library into the main
# module through the main module's element and through a GOT.func slot, into
# itself through its own element, and the main module into the library through
# that element (doc 41, "Table Layout").
POINTERS_LINE = b"dylink_probe: pointers 7 10 52 54"
WASM_PAGE = 65536


def _linked_max_pages() -> int:
    """dylink_probe's maximum as linked, in pages: the max_memory its manifest
    declares (examples/c/dylink_probe/linker.metadata) plus the channel
    allowance the toolchain adds to every linked maximum
    (WASMOS_SDK_CHAN_MEMORY_ALLOWANCE in the tree's staged wasmos-sdk.conf,
    scripts/sdk/BUILD.py; docs/toolchain.md), 0 when no SDK is staged."""
    with open(
        os.path.join(ROOT, "examples", "c", "dylink_probe", "linker.metadata"), "rb"
    ) as f:
        declared = tomllib.load(f)["link"]["max_memory"]
    allowance = 0
    conf = os.path.join(default_build_dir(), "wasmos-sdk", "wasmos-sdk.conf")
    if os.path.isfile(conf):
        with open(conf, encoding="utf-8") as f:
            for line in f:
                key, _, value = line.strip().partition("=")
                if key == "WASMOS_SDK_CHAN_MEMORY_ALLOWANCE" and value:
                    allowance = int(value)
    return (declared + allowance) // WASM_PAGE


# memory.grow and memory.size through the link set's one size: the library
# grows it a page at a time up to the main module's linked maximum (declared
# 4 pages plus the channel allowance), one page past that is refused, and both
# modules read the maximum (doc 41, "WARP: One Instance per Module").
MEMORY_LINE = b"dylink_probe: memory -1 %d %d" % (
    _linked_max_pages(),
    _linked_max_pages(),
)
# examples/c/dylink_alone: a fixed-layout main module whose NEEDED list is
# empty, a link set of one module. add3(4) through its table, then its memory
# grown from 4 pages to 5 (doc 41, "Loading at Spawn").
ALONE_LINE = b"dylink_alone: 7 4 5"
# examples/c/libc_pie: a position-independent main module whose C library is
# libc.wlp -- its data (stdout), a callback into the main module (qsort), and
# its allocator growing the link set's memory (0x5a + 0x5a).
LIBC_SORT_LINE = b"libc_pie: 1 2 3 4"
LIBC_GROW_LINE = b"libc_pie: grown 180"
# A pointer in the main module's own data: the loader runs the main module's
# __wasm_apply_data_relocs as every library's (doc 41, "Initialisation").
# Regression: #697
LIBC_DATA_LINE = b"libc_pie: data two"
# libc.wlp writes into a transfer buffer's window, which the main module reads:
# the library instance's window maps the buffer's frames, and after the buffer
# is unmapped and released, the next buffer's frames at the same offset rather
# than the freed ones (doc 41, "WARP: One Instance per Module").
# Regression: #694
LIBC_WINDOW_LINE = b"libc_pie: windows 1 2"
# examples/c/runtime_pie: the service runtime in libc.wlp resumes a task of the
# main module three times (7) and runs its continuation (x6), settling with
# status 0.
RUNTIME_LINE = b"runtime_pie: 3 42 0"
# examples/c/libui_pie: libui.wlp, which needs libc.wlp, answers
# a hit test for a point inside and one outside a rectangle.
LIBUI_LINE = b"libui_pie: 1 0"
# examples/c/pic_libs_pie: the position-independent nanosvg, TinyVG and
# Monocypher archives in a -pie main module. An 8x4 SVG rectangle survives a
# TinyVG round trip as one shape, and BLAKE2b-512("abc") starts ba80a53f
# (RFC 7693, Appendix A).
PIC_LIBS_LINE = b"pic_libs_pie: 8 4 1 ba80a53f"
# examples/zig/dylink_zig and examples/rust/dylink_rust: fixed-layout main
# modules in Zig and Rust (doc 41, "Consumers in Other Languages") whose task
# libc.wlp resumes three times (7) and continues (x6), and whose block from
# libc.wlp's allocator lies above their own data, which it leaves intact.
ZIG_LINE = b"dylink_zig: 3 42 heap ok"
# examples/c/dylink_c: a C fixed-layout main module, linked without libc.a,
# whose malloc is libc.wlp's over this module's own heap (a block
# between its __heap_base and the end of its initial memory).
C_LINE = b"dylink_c: 3 42 heap ok"
RUST_LINE = b"dylink_rust: 3 42 heap ok"
# examples/c/libc_files: a fixed-layout main module whose link set is itself
# and libc.wlp opens its own package, reads the 8-byte magic and closes it.
# libc.wlp's file calls run on the event loop and request futures it defines
# itself, so no other library has to bind them.
# Regression: #810
LIBC_FILES_LINE = b"libc_files: 8 WASMOSAP 0"
# examples/go/dylink_go: a Go fixed-layout main module whose task libc.wlp
# resumes and continues as above, and whose libc.wlp allocates through the Go
# runtime (strdup's copy lies below a later Go block that grows the memory, and
# survives it). "map ok": the blocks the runtime allocates after a
# transfer-buffer mapping never overlap it, and the mapped bytes survive them.
# Regression: #686.
GO_LINE = b"dylink_go: 3 42 heap ok map ok"
# examples/assemblyscript/dylink_as: the same for an AssemblyScript main
# module, whose libc.wlp allocates through the AssemblyScript runtime, and
# whose runtime skips the mapping as well (Regression: #686). Its start
# function's first allocation writes the end of its initial memory, which ring
# 3 reaches only because a link set's linear-memory windows are published after
# the start functions (Regression: #686).
AS_LINE = b"dylink_as: 3 42 heap ok map ok"
# Every language's fixed-layout main module also takes CBOR from libcbor.wlp
# and vector images from libvg.wlp through the SDK's bindings: a map written
# with libcbor's writer reads back by key (42, "hi"), and an 8x4 SVG rectangle
# measures 8 x 4 and rasterizes opaque red (R 255, A 255); each 0 is a call's
# status.
LIBRARIES_TAIL = b": cbor 0 42 hi vg 0 8 4 255 255"
# Kernel log: the system directory's entry could not be read, which ends the
# library search instead of moving on (doc 41, "Naming and Search").
UNREADABLE_LIBRARY = (
    "[pm] link set: /wasmos/system/lib/libdlprobe.wlp could not be read"
)
# Kernel log: a member of a link set instantiated from its package's AOT
# binary, one build serving whatever load address the link set gives it (doc
# 41, "WARP: One Instance per Module").
AOT_MEMBER = "[warp-driver] link set: using AOT binary for {}"


class _DylinkSession(unittest.TestCase):
    # Rearranges the session's private system tree before boot
    # (QemuConfig.volume_prepare).
    volume_prepare = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        if cls.volume_prepare is not None:
            cfg = replace(cfg, volume_prepare=cls.volume_prepare)
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _cmd_expect(self, cmd: str, needles: list[bytes], timeout_s: int = 30) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        for needle in needles:
            if not self.session.expect_from(start, needle, timeout_s=timeout_s):
                self.fail(
                    f"Expected output not found for '{cmd}': {needle!r}\n"
                    f"--- tail ---\n{self.session.tail()}\n"
                )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_DYLINK_PROBE"),
    "the tree does not run link sets or does not build dylink_probe",
)
class DylinkProbeWarpTest(_DylinkSession):
    def test_a_program_runs_with_the_library_it_needs(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_probe", [PROBE_LINE])

    def test_function_pointers_cross_the_instances(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_probe", [PROBE_LINE, POINTERS_LINE])

    def test_memory_size_is_the_link_sets(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_probe", [MEMORY_LINE])

    def test_a_program_that_needs_no_library_runs_as_a_link_set_of_one(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_alone", [ALONE_LINE])

    def test_a_program_takes_the_c_library_from_libc_wlp(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect(
            "libc_pie",
            [LIBC_SORT_LINE, LIBC_GROW_LINE, LIBC_DATA_LINE, LIBC_WINDOW_LINE],
        )

    def test_a_program_takes_the_service_runtime_from_libc_wlp(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("runtime_pie", [RUNTIME_LINE])

    def test_a_program_takes_the_toolkit_from_libui_wlp(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("libui_pie", [LIBUI_LINE])

    def test_a_program_links_the_position_independent_archives(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("pic_libs_pie", [PIC_LIBS_LINE])

    def test_a_link_set_loads_again_after_its_process_exits(self):
        # Each run builds the link set's address space (a member window per
        # library, the call stubs) and tears it down at exit; a teardown that
        # left a mapping or freed a frame still in use faults a later run.
        # Frames a teardown keeps are not measured here.
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        for _ in range(30):
            self._cmd_expect("dylink_probe", [PROBE_LINE])


@unittest.skipUnless(
    build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT")
    and build_config_enabled("WASMOS_PROBE_DYLINK_PROBE"),
    "the tree does not load AOT binaries of link sets or does not build dylink_probe",
)
class DylinkProbeAotTest(_DylinkSession):
    def test_link_set_members_run_from_their_aot_binaries(self):
        # A fixed-layout main module and its library, and position-
        # independent main modules with the system libraries: every member
        # from its package's AOT binary, with the link set's values bound at
        # load.
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_probe", [PROBE_LINE, POINTERS_LINE, MEMORY_LINE])
        self._cmd_expect(
            "libc_pie",
            [LIBC_SORT_LINE, LIBC_GROW_LINE, LIBC_DATA_LINE, LIBC_WINDOW_LINE],
        )
        self._cmd_expect("libui_pie", [LIBUI_LINE])
        self._cmd_expect("pic_libs_pie", [PIC_LIBS_LINE])
        log = self.session.syslog_tail(1 << 20)
        for member in (
            "dylink-probe",
            "libdlprobe.wlp",
            "libc-pie",
            "libc.wlp",
            "libui-pie",
            "libui.wlp",
            "pic-libs-pie",
        ):
            self.assertIn(
                AOT_MEMBER.format(member),
                log,
                f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
            )


class DylinkLanguagesTest(_DylinkSession):
    def _runs_with_system_libraries(
        self, command: str, line: bytes, package: str
    ) -> None:
        # The session's kernel log is shared by every test of the class: each
        # member must log one more AOT line than before this run.
        before = self.session.syslog_tail(1 << 20)
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect(command, [line, command.encode() + LIBRARIES_TAIL])
        if not build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            return
        log = self.session.syslog_tail(1 << 20)
        for member in (package, "libc.wlp", "libcbor.wlp", "libvg.wlp"):
            marker = AOT_MEMBER.format(member)
            self.assertGreater(
                log.count(marker),
                before.count(marker),
                f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
            )

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_DYLINK_C"),
        "the tree does not build dylink_c",
    )
    def test_a_c_program_takes_libc_from_a_library(self):
        # The package defines none of the C library or the service runtime:
        # malloc and the coroutine runtime are imports the link set binds, and
        # the module exports the heap libc.wlp's allocator manages.
        path = os.path.join(examples_tree_dir(), "probes", "dylink_c.wap")
        with open(path, "rb") as f:
            data = f.read()
        app = parse_wasmos_app(data)
        module = parse_wasm(
            data[app["wasm_offset"] : app["wasm_offset"] + app["wasm_size"]]
        )
        for name in ("malloc", "printf", "wasmos_async_start"):
            self.assertIn(("env", name), module["func_imports"])
        self.assertIn("__heap_base", [name for name, _, _ in module["exports"]])
        self._runs_with_system_libraries("dylink_c", C_LINE, "dylink-c")

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_LIBC_FILES"),
        "the tree does not build libc_files",
    )
    def test_a_link_set_of_libc_wlp_alone_reads_a_file(self):
        # Regression: #810 -- libc.wlp's file layer called the event loop and
        # FS request futures of a separate library it did not name, so a link
        # set holding libc.wlp without it refused to load (an unresolved
        # import). The package names libc.wlp alone, libc.wlp needs nothing,
        # and every function libc.wlp imports is defined in the link set.
        before = self.session.syslog_tail(1 << 20)
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("libc_files", [LIBC_FILES_LINE])
        path = os.path.join(examples_tree_dir(), "probes", "libc_files.wap")
        with open(path, "rb") as f:
            data = f.read()
        app = parse_wasmos_app(data)
        module = parse_wasm(
            data[app["wasm_offset"] : app["wasm_offset"] + app["wasm_size"]]
        )
        self.assertEqual(module["dylink"]["needed"], ["libc.wlp"])
        lib_path = os.path.join(system_tree_dir(), "system", "lib", "libc.wlp")
        with open(lib_path, "rb") as f:
            lib_data = f.read()
        lib_app = parse_wasmos_app(lib_data)
        lib = parse_wasm(
            lib_data[
                lib_app["wasm_offset"] : lib_app["wasm_offset"] + lib_app["wasm_size"]
            ]
        )
        self.assertEqual(lib["dylink"]["needed"], [])
        main_exports = {name for name, _, _ in module["exports"]}
        unbound = [
            name
            for mod, name in lib["func_imports"]
            if mod == "env" and name not in main_exports
        ]
        self.assertEqual(unbound, [], "libc.wlp imports the link set does not define")
        if build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            # The session's kernel log is shared by every test of the class:
            # this run must log one more AOT line per member than before it.
            log = self.session.syslog_tail(1 << 20)
            for member in ("libc-files", "libc.wlp"):
                marker = AOT_MEMBER.format(member)
                self.assertGreater(
                    log.count(marker),
                    before.count(marker),
                    f"{member} not from AOT\n--- kernel log ---\n{log[-4096:]}",
                )

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_DYLINK_ZIG"), "the tree does not build Zig"
    )
    def test_a_zig_program_takes_libc_from_a_library(self):
        self._runs_with_system_libraries("dylink_zig", ZIG_LINE, "dylink-zig")

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_DYLINK_GO"), "the tree does not build Go"
    )
    def test_a_go_program_takes_libc_from_a_library(self):
        self._runs_with_system_libraries("dylink_go", GO_LINE, "dylink-go")

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_DYLINK_AS"),
        "the tree does not build AssemblyScript",
    )
    def test_an_assemblyscript_program_takes_libc_from_a_library(self):
        self._runs_with_system_libraries("dylink_as", AS_LINE, "dylink-as")

    @unittest.skipUnless(
        build_config_enabled("WASMOS_PROBE_DYLINK_RUST"), "the tree does not build Rust"
    )
    def test_a_rust_program_takes_libc_from_a_library(self):
        self._runs_with_system_libraries("dylink_rust", RUST_LINE, "dylink-rust")


def _system_library_unreadable(tree: str) -> None:
    # The library stays in /examples/lib (search directory 3) and a directory
    # of its name is placed in system/lib (directory 1): STAT finds an entry
    # there that is no package, which is not an absent library.
    os.mkdir(os.path.join(tree, "system", "lib", "libdlprobe.wlp"))


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_DYLINK_PROBE"),
    "the tree does not run link sets or does not build dylink_probe",
)
class DylinkProbeSearchTest(_DylinkSession):
    # Regression: PR #660 review -- any failed read moved the library search
    # on, so a later directory's copy replaced a system library that was
    # present but could not be read.
    volume_prepare = staticmethod(_system_library_unreadable)

    def test_an_unreadable_system_library_is_not_replaced_by_a_later_one(self):
        self._cmd_expect("cd /examples/probes", [b"/examples/probes wamos>"])
        self._cmd_expect("dylink_probe", [])
        self.assertNotIn(PROBE_LINE.decode(), self.session.tail())
        log = self.session.syslog_tail(1 << 20)
        self.assertIn(
            UNREADABLE_LIBRARY,
            log,
            f"no read failure\n--- kernel log ---\n{log[-4096:]}",
        )


if __name__ == "__main__":
    unittest.main()
