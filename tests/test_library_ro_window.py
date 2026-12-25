"""A read-only window stays read-only to every library instance of a link set.

A borrower's read-only window (`xfer_buffer_map_borrow(borrow, READ)`,
docs/architecture/12-dma-transfers.md "Read-only windows") is read-only to
everything that writes the borrower's linear memory. In a link set each library
instance sees that memory through a view of its own
(docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"),
and those views carry the access of the main module's: a store into the window
from native code of a native-backed library or from wasm code of a library
instance ends the process, and the owner's bytes stay what the owner wrote.

Three instances of examples/c/native_probe play it: `ro-owner` lends a fresh
buffer READ to each `ro-peer <ep> <case>`, which stores into its read-only
window through a library instance; once the harness has seen the peer end,
`ro-check <ep>` has the owner compare its buffer with what it wrote.

A library's data block is a third writer: dl_load copies the library's data
segments into the block the caller offers (memory_base) through the library
instance's view, in the kernel. examples/c/dlopen_probe, run as `window ro
<ep>` with a borrow from the same owner mapped READ and as `window own` with a
buffer of its own mapped, offers the window as libdla.wlp's block; dl_load
refuses it with WASMOS_ERR_DL_BAD_REQUEST, the window keeps its bytes, and
libdla then loads by dlopen as usual.

Regression: #1054 -- a library instance whose view reached the window's pages
after the window was placed aliased them read/write, in its kernel alias and
in ring 3, so libtls's native code wrote a digest into a CA store every TLS
client trusts.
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

from qemu_test_framework import QemuSession, build_config_enabled, default_config

PROBE = "/boot/examples/native_probe"
DLOPEN_PROBE = "/boot/examples/dlopen_probe"
# The line end is part of the pattern: `ep=16` of an owner printing `ep=164`
# would otherwise already match.
_OWNER_EP = re.compile(rb"\[nb-ro\] owner ep=(\d+)\r?\n")
_STORE_ENDED = re.compile(rb"user page fault terminate|store DID NOT TRAP")
_OWNER_VERDICT = re.compile(rb"\[nb-ro\] owner bytes (intact|CHANGED[^\r\n]*)\r?\n")
_DL_WINDOW = re.compile(rb"\[dl-win\] (ro|own): (refused[^\r\n]*|no [^\r\n]*)\r?\n")


@unittest.skipUnless(
    build_config_enabled("WASMOS_PROBE_NATIVE_PROBE"),
    "the tree does not run link sets or does not build native_probe",
)
class LibraryReadOnlyWindowTest(unittest.TestCase):
    session = None
    owner_ep = None

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=150, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        mark = cls.session.mark()
        cls.session.send(f"spawn {PROBE} ro-owner")
        if not cls.session.expect_from(mark, _OWNER_EP, timeout_s=60):
            tail = cls.session.tail()
            cls.session.close()
            raise RuntimeError(
                f"the owner never printed its endpoint\n--- tail ---\n{tail}"
            )
        cls.owner_ep = _OWNER_EP.search(cls.session.buf[mark:]).group(1).decode()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _expect(self, mark, needle, why):
        found = self.session.expect_from(mark, needle, timeout_s=60)
        self.assertTrue(found, f"{why}\n--- tail ---\n{self.session.tail()}\n")
        return found

    def _store_must_fault(self, case):
        """Run peer `case`; its store into the read-only window must end it
        with a user page fault and leave the owner's bytes unchanged."""
        mark = self.session.mark()
        self.session.send(f"spawn {PROBE} ro-peer {self.owner_ep} {case}")
        self._expect(
            mark, f"[nb-ro] {case}: storing".encode(), f"{case}: the peer never stored"
        )
        self._expect(
            mark, _STORE_ENDED, f"{case}: the peer neither faulted nor survived"
        )
        output = self.session.mark()
        self.session.send(f"spawn {PROBE} ro-check {self.owner_ep}")
        self._expect(
            output, _OWNER_VERDICT, f"{case}: the owner never compared its buffer"
        )
        verdict = _OWNER_VERDICT.search(self.session.buf[output:]).group(1).decode()
        seen = self.session.buf[mark:]
        self.assertEqual(
            verdict,
            "intact",
            f"{case}: a store through a library instance reached the owner's read-only buffer",
        )
        self.assertNotIn(
            b"store DID NOT TRAP",
            seen,
            f"{case}: the store into the read-only window went through",
        )
        self.assertRegex(
            seen,
            rb"user page fault terminate",
            f"{case}: the store into the read-only window did not end the process",
        )
        return seen

    def test_native_code_placed_first(self):
        """nb_fill extends the facade's view over a window placed before."""
        self._store_must_fault("native-after")

    def test_native_code_reached_first(self):
        """The facade's view reached the pages before the window was placed there."""
        seen = self._store_must_fault("native-before")
        self.assertIn(
            b"[nb-ro] native-before: placed where the library reached 1", seen
        )

    def test_wasm_library_placed_first(self):
        """libc.wlp's snprintf stores into a window placed before."""
        self._store_must_fault("wasm-after")

    def test_wasm_library_reached_first(self):
        """libc.wlp's view reached the pages before the window was placed there."""
        seen = self._store_must_fault("wasm-before")
        self.assertIn(b"[nb-ro] wasm-before: placed where the library reached 1", seen)

    def test_unmapped_window_is_ordinary_memory_again(self):
        """A read of the window, its unmap, stores into what it leaves, and the
        window placed again: the library may write ordinary memory on either
        side of a window, never the window."""
        seen = self._store_must_fault("cycle")
        self.assertIn(
            b"[nb-ro] cycle: read 1 unmapped native 1 wasm 1 again 1 next page 1",
            seen,
            "a library could not read the window, or not write the memory around it",
        )

    def _block_on_window_refused(self, case, args):
        """dlopen_probe offers a window as libdla's data block; dl_load must
        refuse it, leave the window's bytes and the kernel alone, and libdla
        must load by dlopen afterwards."""
        if not build_config_enabled("WASMOS_PROBE_DLOPEN_PROBE"):
            self.skipTest("the tree does not build dlopen_probe")
        mark = self.session.mark()
        self.session.send(f"spawn {DLOPEN_PROBE} window {case} {args}".rstrip())
        self._expect(
            mark,
            f"[dl-win] {case}: offering the window".encode(),
            f"{case}: the probe never offered the window",
        )
        self._expect(mark, _DL_WINDOW, f"{case}: dl_load never answered (kernel down?)")
        verdict = _DL_WINDOW.search(self.session.buf[mark:]).group(2).decode()
        self.assertRegex(
            verdict,
            r"^refused 1 rc -?\d+ intact 1 compute 44$",
            f"{case}: dl_load took a window as a library's data block",
        )
        # The kernel still serves the shell.
        self.session.send_command("echo dl-window-alive", timeout_s=30)
        self._expect(mark, b"dl-window-alive", f"{case}: the shell stopped answering")

    def test_data_block_on_a_read_only_window(self):
        """The kernel's copy of the data segments would store through the
        library instance's read-only view of the window."""
        self._block_on_window_refused("ro", self.owner_ep)

    def test_data_block_on_a_writable_window(self):
        """The copy would overwrite the bytes of a buffer mapped writable."""
        self._block_on_window_refused("own", "")


if __name__ == "__main__":
    unittest.main()
