"""A read-only window stays read-only to every library instance of a link set.

A borrower's read-only window (`xfer_buffer_map_borrow(borrow, READ)`,
docs/architecture/12-dma-transfers.md "Read-only windows") is read-only to
everything that writes the borrower's linear memory. In a link set each library
instance sees that memory through a view of its own
(docs/architecture/41-dynamic-libraries.md, "WARP: One Instance per Module"),
and those views carry the access of the main module's: a store into the window
from native code of a native-backed library or from wasm code of a library
instance ends the process, and the owner's bytes stay what the owner wrote.
The fault that ends it is the peer's own, a ring-3 write to a present page the
view maps read-only, at an address inside the window as the library instance
sees it.

Three instances of examples/c/native_probe play it: `ro-owner` lends a fresh
buffer READ to each `ro-peer <ep> <case>`, which stores into its read-only
window through a library instance; once the harness has seen the peer end,
`ro-check <ep>` has the owner compare its buffer with what it wrote.

A library's data segments are a third writer: dl_load copies them, in the
kernel, through the library instance's view, into the block the caller offers
(memory_base) at the offsets the library names. examples/c/dlopen_probe, run as
`window ro <ep>` with a borrow from the same owner mapped READ and as `window
own` with a buffer of its own mapped, offers the window as libdla.wlp's block;
dl_load refuses it with WASMOS_ERR_DL_BAD_REQUEST. Run as `window abs <ep>` and
`window long <ep>` it offers a valid block to a crafted library
(make_bad_library.py) whose segment is at the window's absolute offset, or
runs from just below the window into it; dl_load refuses the library with
WASMOS_ERR_DL_DATA_SEGMENT. Each time the window keeps its bytes, and libdla
then loads by dlopen as usual.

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

PROBE = "/examples/probes/native_probe"
DLOPEN_PROBE = "/examples/probes/dlopen_probe"
# The line end is part of the pattern: `ep=16` of an owner printing `ep=164`
# would otherwise already match.
_OWNER_EP = re.compile(rb"\[nb-ro\] owner ep=(\d+)\r?\n")
_STORE_ENDED = re.compile(rb"user page fault terminate|store DID NOT TRAP")
_OWNER_VERDICT = re.compile(rb"\[nb-ro\] owner bytes (intact|CHANGED[^\r\n]*)\r?\n")
_PEER_WINDOW = re.compile(rb"\[nb-ro\] [a-z-]+: pid (\d+) window (\d+)\r?\n")
# The user-fault line of each architecture (cpu_x86_64.c, cpu_aarch64.c
# terminate_el0): x86_64 names the #PF error code and CR2, aarch64 the ESR and
# FAR.
_FAULT_LINE = re.compile(
    rb"\[cpu\] user page fault terminate pid=(\d+) "
    rb"(?:err=([0-9a-f]+) cr2=([0-9a-f]+)|ec=[0-9a-f]+ esr=([0-9a-f]+) far=([0-9a-f]+))"
)


def _ring3_layout():
    """The ring-3 layout of a link set's library instances, as the kernel the
    test boots was built with (src/kernel/include/warp_ring3.h): library k
    (1..WARP_R3_MEMBER_MAX) has its linear memory at WARP_R3_MEMBER_BASE +
    (k - 1) * WARP_R3_MEMBER_STRIDE + WARP_R3_MEMBER_LINMEM_OFFSET plus the
    linear memory base's sub-page offset, and wasm offset `off` at that plus
    `off`. Each macro is an integer literal or a sum of earlier macros and
    literals."""
    values = {}
    header = os.path.join(ROOT, "src/kernel/include/warp_ring3.h")
    with open(header, encoding="utf-8") as f:
        for name, expr in re.findall(
            r"^#define (\w+) \(?([\w +]+?)\)?$", f.read(), re.M
        ):
            terms = [t.strip() for t in expr.split("+")]
            try:
                values[name] = sum(
                    values[t] if t in values else int(re.sub(r"[uUlL]+$", "", t), 0)
                    for t in terms
                )
            except (KeyError, ValueError):
                continue
    return (
        values["WARP_R3_MEMBER_BASE"],
        values["WARP_R3_MEMBER_STRIDE"],
        values["WARP_R3_MEMBER_LINMEM_OFFSET"],
        values["WARP_R3_MEMBER_MAX"],
    )


MEMBER_BASE, MEMBER_STRIDE, MEMBER_LINMEM_OFFSET, MEMBER_MAX = _ring3_layout()
PAGE = 4096
# native_probe's RO_BYTES: the window's size.
WINDOW_BYTES = 14 * PAGE
# x86_64 #PF error code: P (a present page), W/R (a write), U/S (from ring 3).
PF_PRESENT, PF_WRITE, PF_USER = 1 << 0, 1 << 1, 1 << 2
# AArch64 ESR_EL1: EC 0x24 (a data abort from EL0), ISS.WnR (a write), DFSC
# 0b0011xx (a permission fault, levels 0-3).
ESR_EC_DABT_LOWER = 0x24
ESR_WNR = 1 << 6
_DL_WINDOW = re.compile(
    rb"\[dl-win\] (ro|own|abs|long): (refused[^\r\n]*|no [^\r\n]*)\r?\n"
)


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
        self._assert_window_write_fault(case, seen)
        return seen

    def _assert_window_write_fault(self, case, seen):
        """The peer ended on a write-permission fault on a present page, from
        ring 3, at an address inside its window as a library instance sees it."""
        window = _PEER_WINDOW.search(seen)
        self.assertIsNotNone(window, f"{case}: the peer never named its window")
        pid, offset = int(window.group(1)), int(window.group(2))
        faults = [m for m in _FAULT_LINE.finditer(seen) if int(m.group(1)) == pid]
        self.assertTrue(
            faults,
            f"{case}: no user page fault ended pid {pid}\n--- seen ---\n{seen[-3000:]!r}",
        )
        fault = faults[0]
        if fault.group(2) is not None:
            err, address = int(fault.group(2), 16), int(fault.group(3), 16)
            kind = PF_PRESENT | PF_WRITE | PF_USER
            self.assertEqual(
                err & kind,
                kind,
                f"{case}: err={err:#x} is not a user write to a present page",
            )
        else:
            esr, address = int(fault.group(4), 16), int(fault.group(5), 16)
            self.assertEqual(
                esr >> 26 & 0x3F,
                ESR_EC_DABT_LOWER,
                f"{case}: esr={esr:#x} is not an EL0 data abort",
            )
            self.assertTrue(esr & ESR_WNR, f"{case}: esr={esr:#x} is not a write")
            self.assertEqual(
                esr & 0x3C, 0x0C, f"{case}: esr={esr:#x} is not a permission fault"
            )
        # The window's host address is page-aligned in every view, so the
        # linear memory base's sub-page offset is what makes offset + it a
        # page multiple.
        rel = address - MEMBER_BASE
        member = rel // MEMBER_STRIDE + 1 if rel >= 0 else 0
        self.assertTrue(
            1 <= member <= MEMBER_MAX and rel % MEMBER_STRIDE >= MEMBER_LINMEM_OFFSET,
            f"{case}: the fault at {address:#x} is not in a library instance's linear memory",
        )
        sub = -offset % PAGE
        at = rel % MEMBER_STRIDE - MEMBER_LINMEM_OFFSET - sub
        self.assertTrue(
            offset <= at < offset + WINDOW_BYTES,
            f"{case}: the fault at {address:#x} (offset {at:#x} of library {member}) "
            f"is outside the window [{offset:#x}, {offset + WINDOW_BYTES:#x})",
        )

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

    def test_detaching_one_window_leaves_the_other_read_only(self):
        """A writable window next to the read-only one, reached by both
        library instances and then unmapped: the follow that detaching it
        runs re-points only its own pages."""
        seen = self._store_must_fault("two-windows")
        self.assertIn(
            b"[nb-ro] two-windows: read 1 other native 1 wasm 1 unmapped 1",
            seen,
            "a library could not read the read-only window or write the other one",
        )

    def _block_on_window_refused(self, case, args):
        """dlopen_probe offers a window as libdla's data block; dl_load must
        refuse it, leave the window's bytes and the kernel alone, and libdla
        must load by dlopen afterwards."""
        if not build_config_enabled("WASMOS_PROBE_DLOPEN_PROBE"):
            self.skipTest("the tree does not build dlopen_probe")
        mark = self.session.mark()
        self.session.send(f"spawn {DLOPEN_PROBE} window {case} {args}".rstrip())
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

    def test_data_segment_at_an_absolute_offset(self):
        """A library's segment at `i32.const <window offset>`, its block a
        valid one: the copy would store into the read-only window."""
        self._block_on_window_refused("abs", self.owner_ep)

    def test_data_segment_longer_than_its_block(self):
        """A library's segment at __memory_base but longer than MEM_INFO
        declares, its block one page below the window: the copy would run on
        into the window."""
        self._block_on_window_refused("long", self.owner_ep)


if __name__ == "__main__":
    unittest.main()
