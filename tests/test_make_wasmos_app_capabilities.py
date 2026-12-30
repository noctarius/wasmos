import subprocess
import struct
import tempfile
import unittest
from pathlib import Path

from scripts.qemu_test_framework import default_host_tool_path

# Packed .wap header prefix, in the field order of wasmos_app_header_t in
# scripts/make_wasmos_app.c, up to but excluding subsystem_tag: magic, version,
# header_size, flags, name_len, entry_len, wasm_size, dep_count, cap_count,
# mem_hint_count, compiled_count.
#
# The tag must be located by OFFSET, never from the end of the header:
# region_count follows the tag, so "the last 8 bytes" reads region_count plus
# padding and comes back as zeros.
#
# The prefix is spelled out field by field rather than counted, because the
# format is not append-only -- fields have been removed from the middle, which
# shifts everything after them. A layout change requires revising this string.
_HEADER_PREFIX = "<8sHHIIIIIIII"
_SUBSYSTEM_TAG_OFFSET = struct.calcsize(_HEADER_PREFIX)
_SUBSYSTEM_TAG_LEN = 8
# signature_size follows the tag and region_count.
_SIGNATURE_SIZE_OFFSET = _SUBSYSTEM_TAG_OFFSET + _SUBSYSTEM_TAG_LEN + 4


def _subsystem_tag(header: bytes) -> bytes:
    """Read the subsystem tag out of a packed .wap header."""
    end = _SUBSYSTEM_TAG_OFFSET + _SUBSYSTEM_TAG_LEN
    header_size = struct.unpack_from("<H", header, 10)[0]
    assert (
        header_size >= end
    ), f"header_size {header_size} cannot hold the subsystem tag"
    return header[_SUBSYSTEM_TAG_OFFSET:end].rstrip(b"\0")


class MakeWasmosAppCapabilitiesTest(unittest.TestCase):
    def test_rejects_unknown_and_flagged_capability(self):
        packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(packer.exists(), f"{packer} must exist")

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            wasm_path = td_path / "dummy.wasm"
            out_path = td_path / "dummy.wap"
            wasm_path.write_bytes(b"\x00asm")

            base = [
                str(packer),
                str(wasm_path),
                str(out_path),
                "cap-test",
                "wasmos_main",
                "1",
                "1",
                "4",
            ]

            unknown = subprocess.run(
                base + ["1", "no.such.cap", "0"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(unknown.returncode, 0)
            self.assertIn("unknown capability", unknown.stderr)

            bad_flags = subprocess.run(
                base + ["1", "io.port", "1"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(bad_flags.returncode, 0)
            self.assertIn("unsupported capability flags", bad_flags.stderr)

    def test_writes_default_and_explicit_subsystem_tags(self):
        packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(packer.exists(), f"{packer} must exist")

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            wasm_path = td_path / "dummy.wasm"
            default_manifest = td_path / "default.toml"
            explicit_manifest = td_path / "explicit.toml"
            default_out = td_path / "default.wap"
            explicit_out = td_path / "explicit.wap"
            wasm_path.write_bytes(b"\x00asm")
            default_manifest.write_text(
                "\n".join(
                    [
                        "[package]",
                        'name = "tag-default"',
                        'entry = "wasmos_main"',
                        'kind = "app"',
                        "native = false",
                        "",
                        "[resources]",
                        "stack_pages = 1",
                        "heap_pages = 1",
                    ]
                ),
                encoding="utf-8",
            )
            explicit_manifest.write_text(
                default_manifest.read_text(encoding="utf-8").replace(
                    'kind = "app"\n',
                    'kind = "app"\nsubsystem = "WARP"\n',
                ),
                encoding="utf-8",
            )

            for manifest, out_path in (
                (default_manifest, default_out),
                (explicit_manifest, explicit_out),
            ):
                result = subprocess.run(
                    [
                        str(packer),
                        "--manifest",
                        str(manifest),
                        "--in",
                        str(wasm_path),
                        "--out",
                        str(out_path),
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr)

            default_hdr = default_out.read_bytes()
            explicit_hdr = explicit_out.read_bytes()
            self.assertEqual(_subsystem_tag(default_hdr), b"WASM")
            self.assertEqual(_subsystem_tag(explicit_hdr), b"WARP")


_DEP_NEEDS, _DEP_WANTS, _DEP_PROVIDES = 1, 2, 3
_DEP_KIND_NAME, _DEP_KIND_CLASS = 1, 2


def _manifest(name: str, deps: str = "") -> str:
    return "\n".join(
        [
            "[package]",
            f'name = "{name}"',
            'entry = "initialize"',
            'kind = "service"',
            "",
            "[resources]",
            "stack_pages = 1",
            "heap_pages = 1",
            "",
            deps,
        ]
    )


def _dep_records(wap: bytes) -> list:
    """Decode the dependency table of a packed .wap (name and entry follow the
    header; the table follows them)."""
    header_size = struct.unpack_from("<H", wap, 10)[0]
    name_len, entry_len, _wasm_size, dep_count = struct.unpack_from("<IIII", wap, 16)
    off = header_size + name_len + entry_len
    out = []
    for _ in range(dep_count):
        strength, kind, length = struct.unpack_from("<BBH", wap, off)
        off += 4
        out.append((strength, kind, wap[off : off + length].decode()))
        off += length
    return out


def _cap_records(wap: bytes) -> list:
    """Decode the capability table of a packed .wap: it follows the name, the
    entry and the dependency records."""
    header_size = struct.unpack_from("<H", wap, 10)[0]
    name_len, entry_len, _wasm_size, dep_count, cap_count = struct.unpack_from(
        "<IIIII", wap, 16
    )
    off = header_size + name_len + entry_len
    for _ in range(dep_count):
        length = struct.unpack_from("<BBH", wap, off)[2]
        off += 4 + length
    out = []
    for _ in range(cap_count):
        length, flags = struct.unpack_from("<II", wap, off)
        off += 8
        out.append((wap[off : off + length].decode(), flags))
        off += length
    return out


# Twelve distinct capability names: more records than a package carried when
# the packer and the kernel kept a table of eight.
_TWELVE_CAPS = [
    "ipc.basic",
    "console.owner",
    "system.control",
    "svc.control",
    "keyring.admin",
    "apps.install",
    "keymap.set",
    "fs.inspect",
    "sysfs.register",
    "svc.class",
    "spawn.grant",
    "dma.buffer",
]


class MakeWasmosAppCapabilityCountTest(unittest.TestCase):
    """The packer writes every capability a manifest or the positional form
    declares: the record count follows the declaration, with no bound of the
    packer's own."""

    def setUp(self):
        self.packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(self.packer.exists(), f"{self.packer} must exist")
        self._td = tempfile.TemporaryDirectory()
        self.td = Path(self._td.name)
        self.wasm = self.td / "dummy.wasm"
        self.wasm.write_bytes(b"\x00asm")

    def tearDown(self):
        self._td.cleanup()

    def test_a_manifest_with_twelve_capabilities_packs_all_of_them(self):
        caps = "\n".join(
            f'[[capabilities]]\nname = "{name}"\nflags = {i}\n'
            for i, name in enumerate(_TWELVE_CAPS)
        )
        manifest = self.td / "m.toml"
        manifest.write_text(
            _manifest("svc", '[deps]\nwants = ["fs.vfs"]\n\n' + caps),
            encoding="utf-8",
        )
        out = self.td / "m.wap"
        result = subprocess.run(
            [
                str(self.packer),
                "--manifest",
                str(manifest),
                "--in",
                str(self.wasm),
                "--out",
                str(out),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        wap = out.read_bytes()
        self.assertEqual(
            _cap_records(wap), [(name, i) for i, name in enumerate(_TWELVE_CAPS)]
        )
        # The payload follows the table where the header's counts say.
        self.assertTrue(wap.endswith(b"\x00asm"))

    def test_the_positional_form_packs_twelve_capabilities(self):
        out = self.td / "p.wap"
        pairs = [arg for name in _TWELVE_CAPS for arg in (name, "0")]
        result = subprocess.run(
            [
                str(self.packer),
                str(self.wasm),
                str(out),
                "cap-count",
                "wasmos_main",
                "1",
                "1",
                "4",
                str(len(_TWELVE_CAPS)),
                *pairs,
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(_cap_records(out.read_bytes()), [(n, 0) for n in _TWELVE_CAPS])

    def test_a_positional_count_past_the_pairs_given_is_refused(self):
        out = self.td / "p.wap"
        result = subprocess.run(
            [
                str(self.packer),
                str(self.wasm),
                str(out),
                "cap-count",
                "wasmos_main",
                "1",
                "1",
                "4",
                "4294967295",
                "ipc.basic",
                "0",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid capability argument layout", result.stderr)


class MakeWasmosAppDepsTest(unittest.TestCase):
    def setUp(self):
        self.packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(self.packer.exists(), f"{self.packer} must exist")
        self._td = tempfile.TemporaryDirectory()
        self.td = Path(self._td.name)
        self.wasm = self.td / "dummy.wasm"
        self.wasm.write_bytes(b"\x00asm")

    def tearDown(self):
        self._td.cleanup()

    def _pack(self, text: str):
        manifest = self.td / "m.toml"
        manifest.write_text(text, encoding="utf-8")
        out = self.td / "m.wap"
        result = subprocess.run(
            [
                str(self.packer),
                "--manifest",
                str(manifest),
                "--in",
                str(self.wasm),
                "--out",
                str(out),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        return result, out

    def _check(self, manifests: dict):
        paths = []
        for name, text in manifests.items():
            path = self.td / f"{name}.toml"
            path.write_text(text, encoding="utf-8")
            paths.append(str(path))
        return subprocess.run(
            [str(self.packer), "--check-deps", *paths],
            capture_output=True,
            text=True,
            check=False,
        )

    def test_deps_are_packed_in_declaration_order(self):
        result, out = self._pack(
            _manifest(
                "svc",
                "\n".join(
                    [
                        "[deps]",
                        'needs = ["fs.vfs", "class:block"]',
                        'wants = ["font"]',
                        'provides = ["gfx"]',
                    ]
                ),
            )
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            _dep_records(out.read_bytes()),
            [
                (_DEP_NEEDS, _DEP_KIND_NAME, "fs.vfs"),
                (_DEP_NEEDS, _DEP_KIND_CLASS, "block"),
                (_DEP_WANTS, _DEP_KIND_NAME, "font"),
                (_DEP_PROVIDES, _DEP_KIND_NAME, "gfx"),
            ],
        )

    def test_no_deps_table_packs_no_records(self):
        result, out = self._pack(_manifest("svc"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(_dep_records(out.read_bytes()), [])

    def test_ipc_table_is_refused(self):
        result, _ = self._pack(
            _manifest("svc", '[ipc]\nrequired_endpoint_name = "proc"\n')
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("[deps]", result.stderr)

    def test_invalid_deps_are_refused(self):
        for deps, reason in (
            ('[deps]\nneeds = ["Bad"]', "outside"),
            ('[deps]\nneeds = ["class:abcdefghijklmnop"]', "longer"),
            ('[deps]\nneeds = [""]', "empty"),
            ('[deps]\nneeds = ["vt", "vt"]', "duplicate"),
            ('[deps]\nneeds = "vt"', "array"),
            ('[deps]\nrequires = ["vt"]', "unknown"),
            (
                "[deps]\nwants = [" + ", ".join(f'"s{i}"' for i in range(17)) + "]",
                "more than",
            ),
        ):
            with self.subTest(deps=deps):
                result, _ = self._pack(_manifest("svc", deps))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)

    def test_check_deps_rejects_a_needs_cycle(self):
        result = self._check(
            {
                "a": _manifest("a", '[deps]\nneeds = ["b"]\nprovides = ["a"]'),
                "b": _manifest("b", '[deps]\nneeds = ["class:c"]\nprovides = ["b"]'),
                "c": _manifest("c", '[deps]\nneeds = ["a"]\nprovides = ["class:c"]'),
            }
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("dependency cycle", result.stderr)

    def test_check_deps_accepts_soft_cycles_and_self_provided_classes(self):
        result = self._check(
            {
                # a and b want each other: soft edges never form a cycle.
                "a": _manifest("a", '[deps]\nwants = ["b"]\nprovides = ["a"]'),
                "b": _manifest(
                    "b", '[deps]\nneeds = ["a"]\nwants = ["a"]\nprovides = ["b"]'
                ),
                # A partition driver provides and needs the same class.
                "p": _manifest(
                    "p", '[deps]\nneeds = ["class:block"]\nprovides = ["class:block"]'
                ),
                "d": _manifest("d", '[deps]\nprovides = ["class:block"]'),
            }
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_check_deps_notes_a_need_nobody_provides(self):
        result = self._check({"a": _manifest("a", '[deps]\nneeds = ["ghost"]')})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ghost", result.stderr)


if __name__ == "__main__":
    unittest.main()


_AOT_MANIFEST = """version = 1

[package]
name = "abi-test"
entry = "wasmos_main"
kind = "app"
native = false

[resources]
stack_pages = 1
heap_pages = 1

[[capabilities]]
name = "ipc.basic"
flags = 0
"""
_WASM = b"\x00asm\x01\x00\x00\x00"


class MakeWasmosAppAotTagTest(unittest.TestCase):
    """The host-call table tag of an AOT record is the compiler's: warp_aot
    writes it beside the binary (<binary>.abi) and the packer copies it.

    Regression: 2026-12-06-packer-stamps-own-abi (Copilot review, #130) -- the
    packer stamped its own tree's tag onto every --compiled binary, so a
    .warpbin compiled by an older tree's warp_aot and repacked here was
    labelled current and the kernel bound its imports to the wrong host
    functions."""

    def _pack(self, td: Path, *extra: str) -> subprocess.CompletedProcess:
        packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(packer.exists(), f"{packer} must exist")
        manifest = td / "linker.metadata"
        manifest.write_text(_AOT_MANIFEST)
        wasm = td / "m.wasm"
        wasm.write_bytes(_WASM)
        (td / "m.warpbin").write_bytes(b"compiled-code")
        return subprocess.run(
            [
                str(packer),
                "--manifest",
                str(manifest),
                "--in",
                str(wasm),
                "--out",
                str(td / "m.wap"),
                "--compiled",
                f"aarch64={td / 'm.warpbin'}",
                *extra,
            ],
            capture_output=True,
            text=True,
            check=False,
        )

    @staticmethod
    def _record_tag(wap: bytes) -> int:
        """The first AOT record's host-call table tag: the record follows the
        payload; its fields are machine u16, reserved u16, size u32, tag u32."""
        at = wap.index(_WASM) + len(_WASM)
        return struct.unpack_from("<HHII", wap, at)[3]

    def test_a_binary_without_its_tag_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            result = self._pack(Path(td))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("no host-call table tag", result.stderr)

    def test_the_record_carries_the_compilers_tag(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "m.warpbin.abi").write_text("0x12345678\n")
            result = self._pack(td_path)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                self._record_tag((td_path / "m.wap").read_bytes()), 0x12345678
            )

    def test_hostcall_abi_replaces_the_tag(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "m.warpbin.abi").write_text("0x12345678\n")
            result = self._pack(td_path, "--hostcall-abi", "0x0BADAB10")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                self._record_tag((td_path / "m.wap").read_bytes()), 0x0BADAB10
            )

    def test_a_zero_or_malformed_tag_is_refused(self):
        for text in ("0x0\n", "not-a-tag\n", ""):
            with tempfile.TemporaryDirectory() as td:
                td_path = Path(td)
                (td_path / "m.warpbin.abi").write_text(text)
                result = self._pack(td_path)
                self.assertNotEqual(result.returncode, 0, f"tag {text!r} was accepted")

    @staticmethod
    def _record_cpu_features(wap: bytes) -> int:
        """The first AOT record's required CPU features (v17): the record's
        fields are machine u16, kind u16, size u32, tag u32, features u32."""
        at = wap.index(_WASM) + len(_WASM)
        return struct.unpack_from("<HHIII", wap, at)[4]

    def test_the_record_carries_the_compilers_cpu_features_signed(self):
        """warp_aot writes the CPU features the code requires on the sidecar's
        second line (WASMOS_APP_CPU_AARCH64_LSE = 1 for LSE atomics); the
        packer copies them into the v17 record, which the signature covers:
        the record precedes the signature record that ends the package."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "m.warpbin.abi").write_text("0x12345678\n0x00000001\n")
            (td_path / "seed.hex").write_text("11" * 32 + "\n")
            result = self._pack(td_path, "--sign", str(td_path / "seed.hex"))
            self.assertEqual(result.returncode, 0, result.stderr)
            wap = (td_path / "m.wap").read_bytes()
            version = struct.unpack_from("<H", wap, 8)[0]
            self.assertEqual(version, 17)
            self.assertEqual(self._record_tag(wap), 0x12345678)
            self.assertEqual(self._record_cpu_features(wap), 1)
            signature_size = struct.unpack_from("<I", wap, _SIGNATURE_SIZE_OFFSET)[0]
            self.assertGreater(signature_size, 0)
            record_end = wap.index(_WASM) + len(_WASM) + 16
            self.assertLessEqual(record_end, len(wap) - signature_size)
            self.assertEqual(
                wap[
                    len(wap)
                    - signature_size
                    - len(b"compiled-code") : len(wap)
                    - signature_size
                ],
                b"compiled-code",
            )

    def test_a_tag_only_sidecar_is_the_baseline(self):
        """An older warp_aot wrote the tag alone; its code requires nothing."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "m.warpbin.abi").write_text("0x12345678\n")
            result = self._pack(td_path)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                self._record_cpu_features((td_path / "m.wap").read_bytes()), 0
            )

    def test_malformed_cpu_features_are_refused(self):
        for text in (
            "0x12345678\nlse\n",
            "0x12345678\n0x1 0x2\n",
            "0x12345678\n0x100000000\n",
        ):
            with tempfile.TemporaryDirectory() as td:
                td_path = Path(td)
                (td_path / "m.warpbin.abi").write_text(text)
                result = self._pack(td_path)
                self.assertNotEqual(
                    result.returncode, 0, f"sidecar {text!r} was accepted"
                )


_FLAG_APP, _FLAG_LIBRARY = 1 << 2, 1 << 8


class MakeWasmosAppLibraryTest(unittest.TestCase):
    """kind = "library" packs a library package (.wlp): the LIBRARY flag, no
    entry, nothing requested of a spawner; any kind the packer does not know is
    refused instead of becoming an app
    (docs/architecture/41-dynamic-libraries.md, "Library Packages")."""

    def _pack(self, td: Path, package: str, extra: str = ""):
        packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(packer.exists(), f"{packer} must exist")
        manifest = td / "linker.metadata"
        manifest.write_text(f"[package]\n{package}\n{extra}", encoding="utf-8")
        wasm = td / "m.wasm"
        wasm.write_bytes(b"\x00asm\x01\x00\x00\x00")
        return subprocess.run(
            [
                str(packer),
                "--manifest",
                str(manifest),
                "--in",
                str(wasm),
                "--out",
                str(td / "m.wlp"),
            ],
            capture_output=True,
            text=True,
            check=False,
        )

    @staticmethod
    def _header(wap: bytes):
        return struct.unpack_from(_HEADER_PREFIX, wap, 0)

    def test_library_kind_sets_the_library_flag_and_no_entry(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            result = self._pack(td_path, 'name = "libt"\nkind = "library"')
            self.assertEqual(result.returncode, 0, result.stderr)
            hdr = self._header((td_path / "m.wlp").read_bytes())
            flags, entry_len, cap_count = hdr[3], hdr[5], hdr[8]
            self.assertEqual(flags, _FLAG_LIBRARY)
            self.assertEqual(entry_len, 0)
            self.assertEqual(cap_count, 0)

    def test_library_with_an_entry_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            result = self._pack(
                Path(td), 'name = "libt"\nentry = "wasmos_main"\nkind = "library"'
            )
            self.assertNotEqual(result.returncode, 0)

    def test_library_requesting_anything_of_a_spawner_is_refused(self):
        for request, extra in (
            ("native = true", ""),
            ("wants_tty = true", ""),
            ("wants_gui = true", ""),
            ("storage_bootstrap = true", ""),
            ("", '[[capabilities]]\nname = "ipc.basic"\n'),
        ):
            with tempfile.TemporaryDirectory() as td:
                result = self._pack(
                    Path(td), f'name = "libt"\nkind = "library"\n{request}', extra
                )
                self.assertNotEqual(
                    result.returncode, 0, f"library with {request or extra!r} packed"
                )
                self.assertIn("library requests nothing", result.stderr)

    def test_an_unknown_kind_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            result = self._pack(
                Path(td), 'name = "t"\nentry = "wasmos_main"\nkind = "aplication"'
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('unknown package kind "aplication"', result.stderr)

    def test_an_app_still_packs_as_an_app(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            result = self._pack(
                td_path, 'name = "t"\nentry = "wasmos_main"\nkind = "app"'
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                self._header((td_path / "m.wlp").read_bytes())[3], _FLAG_APP
            )


def _dylink_needed(wasm: bytes):
    """The first section's name and its dylink.0 NEEDED list (None when the
    first section is no dylink.0 or has no NEEDED subsection)."""

    def leb(b, i):
        v = s = 0
        while True:
            x = b[i]
            i += 1
            v |= (x & 0x7F) << s
            s += 7
            if x < 0x80:
                return v, i

    i = 8
    if wasm[i] != 0:
        return None
    size, i = leb(wasm, i + 1)
    end = i + size
    n, i = leb(wasm, i)
    if wasm[i : i + n] != b"dylink.0":
        return None
    i += n
    while i < end:
        kind = wasm[i]
        length, i = leb(wasm, i + 1)
        if kind == 2:
            count, j = leb(wasm, i)
            names = []
            for _ in range(count):
                k, j = leb(wasm, j)
                names.append(wasm[j : j + k].decode())
                j += k
            return names
        i += length
    return None


class MakeWasmosAppSetNeededTest(unittest.TestCase):
    """--set-needed writes a fixed-layout main module's [libraries] needed list
    into its dylink.0 NEEDED subsection, which the loader reads for every
    link-set member (docs/architecture/41-dynamic-libraries.md)."""

    # A module with a type section only: (func) type, nothing else.
    _PLAIN = b"\x00asm\x01\x00\x00\x00" + b"\x01\x04\x01\x60\x00\x00"
    # The same with a leading dylink.0 carrying MEM_INFO 16/2/1/0 and NEEDED
    # ["old.wlp"].
    _DYLINK = (
        b"\x00asm\x01\x00\x00\x00"
        + b"\x00\x1a\x08dylink.0"
        + b"\x01\x04\x10\x02\x01\x00"
        + b"\x02\x09\x01\x07old.wlp"
        + b"\x01\x04\x01\x60\x00\x00"
    )

    def _run(self, td: Path, wasm: bytes, libraries: str):
        packer = Path(default_host_tool_path("make_wasmos_app"))
        self.assertTrue(packer.exists(), f"{packer} must exist")
        manifest = td / "linker.metadata"
        manifest.write_text(
            '[package]\nname = "m"\nentry = "wasmos_main"\nkind = "app"\n' + libraries,
            encoding="utf-8",
        )
        (td / "in.wasm").write_bytes(wasm)
        result = subprocess.run(
            [
                str(packer),
                "--set-needed",
                str(manifest),
                str(td / "in.wasm"),
                str(td / "out.wasm"),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        out = td / "out.wasm"
        return result, out.read_bytes() if out.exists() else b""

    def test_a_module_without_dylink_gets_one_first(self):
        with tempfile.TemporaryDirectory() as td:
            result, out = self._run(
                Path(td), self._PLAIN, '[libraries]\nneeded = ["a.wlp", "b.wlp"]\n'
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(_dylink_needed(out), ["a.wlp", "b.wlp"])
            self.assertTrue(out.endswith(b"\x01\x04\x01\x60\x00\x00"))

    def test_the_list_replaces_needed_and_keeps_mem_info(self):
        with tempfile.TemporaryDirectory() as td:
            result, out = self._run(
                Path(td), self._DYLINK, '[libraries]\nneeded = ["new.wlp"]\n'
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(_dylink_needed(out), ["new.wlp"])
            self.assertIn(b"\x01\x04\x10\x02\x01\x00", out)
            self.assertNotIn(b"old.wlp", out)

    def test_no_list_leaves_the_module_unchanged(self):
        with tempfile.TemporaryDirectory() as td:
            result, out = self._run(Path(td), self._DYLINK, "")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(out, self._DYLINK)

    def test_a_name_that_is_no_library_package_is_refused(self):
        for bad in ('"liba.so"', '"dir/liba.wlp"', '""'):
            with tempfile.TemporaryDirectory() as td:
                result, _ = self._run(
                    Path(td), self._PLAIN, f"[libraries]\nneeded = [{bad}]\n"
                )
                self.assertNotEqual(result.returncode, 0, f"{bad} was accepted")
