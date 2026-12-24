#!/usr/bin/env python3
"""`wasm_inspect.parse_wasm` must walk an import section whose module imports
its memory and table, as every library and -pie main module does
(docs/architecture/41-dynamic-libraries.md), and report the libraries a module
needs from its dylink.0 section; a package's flags name its kind.

An import's table type is `reftype limits` and its memory type is `limits`,
`limits` being `flags min [max if flags & 1]` (WebAssembly core spec 5.3.5-7).
The modules are built here byte by byte, so nothing is read from a build.

Regression: #670 -- the table's limits were never read and the memory's flag
was read as its minimum, so the next import's name ran past the end of the
section: `wasm_inspect.py libc.wlp` stopped with "unexpected end of file".
"""

import os
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))

import wasm_inspect  # noqa: E402


def _name(text: str) -> bytes:
    raw = text.encode()
    return bytes([len(raw)]) + raw


def _section(section_id: int, payload: bytes) -> bytes:
    return bytes([section_id, len(payload)]) + payload


def _module(imports: list[bytes]) -> bytes:
    types = _section(1, bytes([1, 0x60, 0, 0]))  # one type: () -> ()
    section = _section(2, bytes([len(imports)]) + b"".join(imports))
    return b"\0asm\1\0\0\0" + types + section


def _import(module: str, field: str, desc: bytes) -> bytes:
    return _name(module) + _name(field) + desc


class ImportSectionTest(unittest.TestCase):
    def _kinds(self, imports: list[bytes]) -> list[tuple[str, str, str]]:
        return wasm_inspect.parse_wasm(_module(imports))["imports"]

    def test_imports_after_a_memory_with_a_maximum_are_read(self):
        kinds = self._kinds(
            [
                _import("env", "memory", bytes([2, 1, 4, 32])),
                _import("env", "f", bytes([0, 0])),
            ]
        )
        self.assertEqual(kinds, [("env", "memory", "memory"), ("env", "f", "func")])

    def test_imports_after_a_memory_without_a_maximum_are_read(self):
        kinds = self._kinds(
            [
                _import("env", "memory", bytes([2, 0, 4])),
                _import("env", "f", bytes([0, 0])),
            ]
        )
        self.assertEqual(kinds, [("env", "memory", "memory"), ("env", "f", "func")])

    def test_imports_after_a_table_are_read(self):
        kinds = self._kinds(
            [
                _import("env", "__indirect_function_table", bytes([1, 0x70, 0, 3])),
                _import("env", "t2", bytes([1, 0x70, 1, 3, 9])),
                _import("GOT.mem", "stdout", bytes([3, 0x7F, 1])),
                _import("env", "f", bytes([0, 0])),
            ]
        )
        self.assertEqual(
            kinds,
            [
                ("env", "__indirect_function_table", "table"),
                ("env", "t2", "table"),
                ("GOT.mem", "stdout", "global"),
                ("env", "f", "func"),
            ],
        )


def _dylink(needed: list[str]) -> bytes:
    mem_info = bytes([32, 4, 2, 0])  # memory 32 (2^4), table 2 (2^0)
    names = bytes([len(needed)]) + b"".join(_name(n) for n in needed)
    subsections = bytes([1, len(mem_info)]) + mem_info + bytes([2, len(names)]) + names
    return _section(0, _name("dylink.0") + subsections)


class DylinkTest(unittest.TestCase):
    def test_the_needed_libraries_are_listed_in_order(self):
        module = b"\0asm\1\0\0\0" + _dylink(["libcbor.wlp", "libc.wlp"])
        dylink = wasm_inspect.parse_wasm(module)["dylink"]
        self.assertEqual(dylink["needed"], ["libcbor.wlp", "libc.wlp"])
        self.assertEqual(dylink["mem_info"], (32, 4, 2, 0))

    def test_a_module_without_dylink_is_static(self):
        self.assertIsNone(wasm_inspect.parse_wasm(_module([]))["dylink"])


class PackageKindTest(unittest.TestCase):
    def test_the_library_flag_makes_a_library(self):
        self.assertEqual(wasm_inspect.package_kind(1 << 8), "library")

    def test_each_role_names_its_kind(self):
        self.assertEqual(wasm_inspect.package_kind(1 << 0), "driver")
        self.assertEqual(wasm_inspect.package_kind(1 << 1), "service")
        self.assertEqual(wasm_inspect.package_kind(1 << 2), "app")
        self.assertEqual(wasm_inspect.package_kind(0), "unknown")

    def test_a_native_package_says_so(self):
        self.assertEqual(
            wasm_inspect.package_kind((1 << 0) | (1 << 4)), "native driver"
        )

    def test_flags_are_named_in_bit_order(self):
        self.assertEqual(
            wasm_inspect.flag_names((1 << 1) | (1 << 4) | (1 << 7) | (1 << 20)),
            ["service", "native", "wants-gui", "0x100000"],
        )


if __name__ == "__main__":
    unittest.main()
