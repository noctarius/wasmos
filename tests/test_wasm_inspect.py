#!/usr/bin/env python3
"""`wasm_inspect.parse_wasm` must walk an import section whose module imports
its memory and table, as every library and -pie main module does
(docs/architecture/41-dynamic-libraries.md).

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


if __name__ == "__main__":
    unittest.main()
