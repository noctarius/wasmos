"""WARP executes the threads proposal's atomic read-modify-write opcodes.

C11 <stdatomic.h> fetch_add/sub/and/or/xor, exchange and compare_exchange
compile, with -matomics, to the 0xFE atomic.rmw and atomic.rmw.cmpxchg opcodes
at 8, 16, 32 and 64 bits. Each returns the value memory held before it, is
sequentially consistent, and traps on an address its width does not align
(docs/architecture/06-memory-management.md, "WASM Atomics").
examples/c/atomic_probe checks every operation's result and the memory after
it, runs a misaligned fetch-add, and, as two processes on one transfer buffer
(docs/architecture/12, "CPU windows"), updates shared counters and spin locks
from two CPUs at once without losing an update.

Regression: #329 -- WARP did not decode the read-modify-write opcodes, so a
module using any of them failed to compile when it was spawned.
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

from qemu_test_framework import QemuSession, default_config

# The line end is part of the pattern: matched against output that is still
# arriving, `ep=16` of a peer printing `ep=164` would otherwise already match.
_PEER_EP = re.compile(rb"\[atomic-rmw\] peer ep=(\d+)\r?\n")
_CONTENTION_OK = re.compile(
    rb"\[atomic-rmw\] contention ok rounds=(\d+) retries=(\d+) interleaved=(\d+)/(\d+)"
)


class WasmAtomicRmwTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=300, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        if not cls.session.settle():
            tail = cls.session.tail()
            cls.session.close()
            raise RuntimeError(
                f"system never went idle after boot\n--- tail ---\n{tail}\n"
            )

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_a_every_operation_returns_the_old_value(self) -> None:
        assert self.session is not None
        mark = self.session.send_command(
            "spawn /boot/examples/atomic_probe", timeout_s=30
        )
        self.assertTrue(
            self.session.expect_from(mark, b"[atomic-rmw] ok", timeout_s=60),
            f"atomic_probe did not complete\n--- tail ---\n{self.session.tail()}",
        )
        self.assertNotIn(b"[atomic-rmw] FAILED", bytes(self.session.buf[mark:]))

    def test_b_misaligned_read_modify_write_traps(self) -> None:
        assert self.session is not None
        mark = self.session.send_command(
            "spawn /boot/examples/atomic_probe misaligned", timeout_s=30
        )
        # The trap ends the app's entry with a failure.
        self.assertTrue(
            self.session.expect_from(mark, b"[pm] app entry failed", timeout_s=60),
            f"the misaligned fetch-add did not end the app\n--- tail ---\n"
            f"{self.session.tail()}",
        )
        self.assertNotIn(
            b"[atomic-rmw] misaligned fetch-add did not trap",
            bytes(self.session.buf[mark:]),
            "a misaligned 4-byte read-modify-write did not trap",
        )

    def test_c_two_processes_lose_no_update(self) -> None:
        assert self.session is not None
        mark = self.session.mark()
        self.session.send("spawn /boot/examples/atomic_probe peer")
        if not self.session.expect_from(mark, _PEER_EP, timeout_s=60):
            self.fail(
                "the peer never printed its endpoint.\n--- tail ---\n"
                f"{self.session.tail()}\n"
            )
        ep = _PEER_EP.search(self.session.buf[mark:]).group(1).decode()
        self.session.send(f"spawn /boot/examples/atomic_probe owner {ep}")
        self.assertTrue(
            self.session.expect_from(mark, _CONTENTION_OK, timeout_s=240),
            f"the contention run did not complete\n--- tail ---\n"
            f"{self.session.tail()}",
        )
        output = bytes(self.session.buf[mark:])
        self.assertNotIn(b"[atomic-rmw] FAILED", output)
        found = _CONTENTION_OK.search(output)
        rounds, retries, owner_saw, peer_saw = (int(g) for g in found.groups())
        print(
            f"atomic_probe contention: {rounds} rounds, {retries} compare-exchange "
            f"retries, {owner_saw}/{peer_saw} of the other side's updates landed "
            f"during each side's rounds"
        )
        if self.session.cfg.smp_count > 1:
            # On more than one CPU the two sides run their rounds together; a
            # run in which neither saw the other's updates contended nothing.
            self.assertGreater(
                owner_saw + peer_saw,
                0,
                "the two processes took turns instead of running together",
            )


if __name__ == "__main__":
    unittest.main()
