"""The opcode IDL's validation (scripts/gen_abi_opcodes.py), exercised on small
IDLs built in place. Needs neither PyYAML nor a build, so it belongs to the
host-tools battery.

Opcode values are endpoint-scoped and repeat across subsystems, except a value
only the kernel may send (`sender: kernel`): the kernel refuses a guest send of
that type to any destination, so a guest opcode given the same value in any
subsystem could never be sent.
"""

import io
import os
import sys
import unittest
from contextlib import redirect_stderr

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts import gen_abi_opcodes as gen


def _idl(*subsystems):
    return {"abi_version": 1, "subsystems": list(subsystems)}


def _subsystem(sid, name, *opcodes):
    return {"id": sid, "name": name, "range": [0, 0xFFFF], "opcodes": list(opcodes)}


def _op(symbol, value, **extra):
    return {"symbol": symbol, "value": value, "kind": "req", **extra}


class OpcodeIdlValidationTest(unittest.TestCase):
    def _refused(self, idl):
        err = io.StringIO()
        with redirect_stderr(err), self.assertRaises(SystemExit) as cm:
            gen.Model(idl)
        self.assertNotEqual(cm.exception.code, 0)
        return err.getvalue()

    def test_values_repeat_across_subsystems(self):
        model = gen.Model(
            _idl(
                _subsystem(0, "proc", _op("PROC_A", 0x200)),
                _subsystem(1, "gfx", _op("GFX_A", 0x200)),
            )
        )
        self.assertEqual(model.symbols, {"PROC_A": 0x200, "GFX_A": 0x200})

    # Regression: #542 -- GFX_IPC_ALLOW_TRANSIENT was first given 0x214, the
    # value of the kernel-only PROC_IPC_CHILD_READY. The generator accepted it,
    # the kernel refused every send of it, and the app saw only "could not
    # send"; finding why cost a debugging round in #541.
    def test_a_value_only_the_kernel_sends_is_refused_in_any_subsystem(self):
        message = self._refused(
            _idl(
                _subsystem(0, "proc", _op("PROC_CHILD", 0x214, sender="kernel")),
                _subsystem(1, "gfx", _op("GFX_GRANT", 0x214)),
            )
        )
        self.assertIn("GFX_GRANT", message)
        self.assertIn("PROC_CHILD", message)

    def test_the_kernel_only_set_is_the_flagged_opcodes(self):
        model = gen.Model(
            _idl(
                _subsystem(
                    0,
                    "proc",
                    _op("PROC_CHILD", 0x214, sender="kernel"),
                    _op("PROC_SPAWN", 0x213),
                ),
                _subsystem(1, "events", _op("HANGUP", 0xFF03, sender="kernel")),
            )
        )
        self.assertEqual(model.kernel_only, {0x214: "PROC_CHILD", 0xFF03: "HANGUP"})

    def test_two_kernel_only_opcodes_cannot_share_a_value(self):
        message = self._refused(
            _idl(
                _subsystem(0, "proc", _op("PROC_CHILD", 0x214, sender="kernel")),
                _subsystem(1, "events", _op("EVENT", 0x214, sender="kernel")),
            )
        )
        self.assertIn("both kernel-only", message)

    def test_an_unknown_sender_is_refused(self):
        self._refused(_idl(_subsystem(0, "proc", _op("PROC_A", 0x200, sender="pm"))))


if __name__ == "__main__":
    unittest.main()
