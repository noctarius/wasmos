"""The error IDL's numbering guarantees (scripts/gen_abi_errors.py).

A packed error is -((domain_id << 16) | local_code), and a local code is the
code's position in its domain's list. Guests carry these numbers compiled in
(SDK and sysroot apps, signed packages, the Go/Rust/Zig/AssemblyScript
bindings), so a number, once assigned, is permanent: codes are appended, never
inserted, reordered or removed (skills/wasmos-add-error). abi/errors.lock
records every assigned number, and the generator refuses an IDL that disagrees
with it.

The guard cases build small IDLs in place and need no PyYAML; the case that
reads the checked-in IDL needs it, as the generator itself does.
"""

import io
import os
import sys
import unittest
from contextlib import redirect_stderr

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

from scripts import gen_abi_errors as gen


def _idl(**domains):
    return {
        "abi_version": 1,
        "transport": [{"name": "OK", "value": 0}, {"name": "ERR", "value": -1}],
        "domains": {
            name: {"id": did, "codes": [{"name": c} for c in codes]}
            for name, (did, codes) in domains.items()
        },
    }


def _lock_of(idl):
    return gen.parse_lock(gen.emit_lock(gen.Model(idl)))


class CheckedInNumbersTest(unittest.TestCase):
    # Regression: #1036 -- proc_pm.KERNEL_OWNED_DEVICE was inserted after
    # GRANT_NOT_AUTHORIZED (37) instead of appended, so every proc_pm code from
    # META_BAD_DESC on moved up by one and every guest built before it decoded
    # the kernel's replies as the neighbouring error. The generated files agreed
    # with the reordered IDL, so the --check gate passed.
    def test_proc_pm_codes_keep_their_numbers(self):
        model = gen.Model(gen.load_idl())
        packed = {p["label"]: p["packed"] for p in model.packed}
        proc_pm = 2 << 16
        expected = {
            "proc_pm.KILL_NOT_CHILD": proc_pm | 36,
            "proc_pm.GRANT_NOT_AUTHORIZED": proc_pm | 37,
            "proc_pm.META_BAD_DESC": proc_pm | 38,
            "proc_pm.ASSET_TOO_LARGE": proc_pm | 42,
            "proc_pm.SIGNED_FILE_BAD_REPLY": proc_pm | 53,
        }
        self.assertEqual({k: packed.get(k) for k in expected}, expected)

    def test_checked_in_idl_agrees_with_the_lock(self):
        model = gen.Model(gen.load_idl())
        with open(gen.LOCK_PATH, "r", encoding="utf-8") as f:
            locked = gen.parse_lock(f.read())
        self.assertEqual(gen.lock_violations(model, locked), [])


class LockGuardTest(unittest.TestCase):
    BASE = _idl(none=(0, []), dom=(5, ["A", "B", "C"]))

    def test_appending_a_code_is_accepted(self):
        grown = _idl(none=(0, []), dom=(5, ["A", "B", "C", "D"]))
        self.assertEqual(gen.lock_violations(gen.Model(grown), _lock_of(self.BASE)), [])

    def test_inserting_a_code_is_refused(self):
        inserted = _idl(none=(0, []), dom=(5, ["A", "NEW", "B", "C"]))
        problems = gen.lock_violations(gen.Model(inserted), _lock_of(self.BASE))
        self.assertEqual(len(problems), 2, problems)
        self.assertTrue(any("dom.B" in p for p in problems), problems)
        self.assertTrue(any("dom.C" in p for p in problems), problems)

    def test_removing_a_code_is_refused(self):
        removed = _idl(none=(0, []), dom=(5, ["A", "B"]))
        problems = gen.lock_violations(gen.Model(removed), _lock_of(self.BASE))
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("dom.C", problems[0])

    def test_renumbering_a_domain_is_refused(self):
        moved = _idl(none=(0, []), dom=(6, ["A", "B", "C"]))
        problems = gen.lock_violations(gen.Model(moved), _lock_of(self.BASE))
        self.assertTrue(any("domain dom" in p for p in problems), problems)

    def test_changing_a_transport_value_is_refused(self):
        changed = _idl(none=(0, []), dom=(5, ["A", "B", "C"]))
        changed["transport"][1]["value"] = -2
        problems = gen.lock_violations(gen.Model(changed), _lock_of(self.BASE))
        self.assertTrue(any("transport ERR" in p for p in problems), problems)

    def test_the_generator_stops_on_a_violation(self):
        inserted = _idl(none=(0, []), dom=(5, ["A", "NEW", "B", "C"]))
        err = io.StringIO()
        with redirect_stderr(err), self.assertRaises(SystemExit) as cm:
            gen.check_lock(gen.Model(inserted), _lock_of(self.BASE))
        self.assertNotEqual(cm.exception.code, 0)
        self.assertIn("dom.B", err.getvalue())

    def test_the_lock_round_trips(self):
        model = gen.Model(self.BASE)
        locked = gen.parse_lock(gen.emit_lock(model))
        self.assertEqual(locked["code dom.C"], 3)
        self.assertEqual(locked["domain dom"], 5)
        self.assertEqual(locked["transport ERR"], -1)


if __name__ == "__main__":
    unittest.main()
