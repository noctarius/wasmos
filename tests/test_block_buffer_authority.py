"""A block buffer is reachable only by the process it belongs to.

A process's 8 KiB block buffer is named by its physical address. Neither the
kernel nor a block server may treat knowing that address as permission to use
it: examples/c/block_dma_probe plays both an ordinary, capability-less
application that names another process's buffer and the victims whose buffers
it names.

- `block_dma_probe victim <tag> <ms>` fills its own buffer with a marker,
  prints the address, and reports after <ms> whether the marker is whole.
- `block_dma_probe hostcall <phys>` calls block_buffer_copy and
  block_buffer_write on a victim's address.
- `block_dma_probe dma <phys> <id>...` sends BLOCK_IPC_READ_REQ with a
  block-buffer destination naming a victim's address, to the boot disk's
  driver (ATA on x86_64, virtio-blk on aarch64) and to its first partition
  (the partition manager's endpoint).

Each victim has an attacker of its own, so a marker one attack altered is not
read as the other's. Run it under both runtimes: each wires block_buffer_copy
and block_buffer_write separately (src/kernel/warp/link.cpp,
src/kernel/wasm3/link.c).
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

from qemu_test_framework import QemuSession, default_config, storage_layout

# How long a victim keeps its marker before checking it. The attacker runs in
# between; generous, because wasm3 under TCG starts a module slowly.
VICTIM_MS = 25000


def _victim_phys(tag: str) -> "re.Pattern[bytes]":
    # The line end is part of the pattern: matched against output that is still
    # arriving, a prefix of the address would otherwise already match.
    return re.compile(rb"\[bdp\] victim " + tag.encode() + rb" phys=0x([0-9a-f]+)\r?\n")


def _victim_verdict(tag: str) -> "re.Pattern[bytes]":
    return re.compile(
        rb"\[bdp\] victim " + tag.encode() + rb" (intact|altered[^\r\n]*)"
    )


class BlockBufferAuthorityTest(unittest.TestCase):
    session = None

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=180, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _tail(self) -> str:
        assert self.session is not None
        return f"\n--- tail ---\n{self.session.tail()}\n"

    def _start_victim(self, tag: str) -> "tuple[int, int]":
        """Start a victim; return (mark, its buffer's physical address)."""
        assert self.session is not None
        mark = self.session.mark()
        self.session.send(
            f"spawn /boot/examples/block_dma_probe victim {tag} {VICTIM_MS}"
        )
        pattern = _victim_phys(tag)
        if not self.session.expect_from(mark, pattern, timeout_s=60):
            self.fail(f"victim {tag} never printed its buffer's address{self._tail()}")
        phys = int(pattern.search(self.session.buf[mark:]).group(1), 16)
        return mark, phys

    def _verdict(self, mark: int, tag: str) -> bytes:
        assert self.session is not None
        pattern = _victim_verdict(tag)
        if not self.session.expect_from(
            mark, pattern, timeout_s=VICTIM_MS // 1000 + 60
        ):
            self.fail(f"victim {tag} never reported its marker{self._tail()}")
        return pattern.search(self.session.buf[mark:]).group(1)

    def test_a_host_calls_refuse_another_process_buffer(self):
        """block_buffer_copy/write on another process's buffer are refused.

        Regression: #839 -- both host calls accepted any address that was the
        live block buffer of ANY process, with no owner check, so any guest
        could read or rewrite the sectors in transit between a filesystem
        backend and its block driver, and on x86_64 rewrite ATA's PRD table and
        redirect device DMA.
        """
        assert self.session is not None
        mark, phys = self._start_victim("hc")
        self.session.send(f"spawn /boot/examples/block_dma_probe hostcall {phys:x}")
        if not self.session.expect_from(mark, b"[bdp] hostcall done", timeout_s=60):
            self.fail(f"the attacker never finished{self._tail()}")
        output = bytes(self.session.buf[mark:])
        for call in (b"copy", b"write"):
            line = re.search(
                rb"\[bdp\] hostcall " + call + rb" rc=(-?\d+) (\S+)", output
            )
            self.assertIsNotNone(
                line, f"block_buffer_{call.decode()} printed no status"
            )
            self.assertNotEqual(
                int(line.group(1)),
                0,
                f"block_buffer_{call.decode()} on another process's buffer succeeded"
                f"{self._tail()}",
            )
            self.assertEqual(
                line.group(2),
                b"block.NOT_OWNER",
                f"block_buffer_{call.decode()} was refused with {line.group(2)!r}, "
                f"not block.NOT_OWNER{self._tail()}",
            )
        self.assertEqual(
            self._verdict(mark, "hc"),
            b"intact",
            f"another process rewrote the victim's block buffer{self._tail()}",
        )

    def test_b_block_servers_refuse_a_physical_destination(self):
        """A read into a block buffer named by address is refused, by disk and partition.

        Regression: #842 -- virtio-blk and ATA used a request's dst_phys as the
        device's DMA address after only a non-zero check, and the partition
        manager forwarded it unchanged, so any guest that could reach a block
        endpoint made the device write sectors to a physical address of its
        choosing (kernel memory included) or, on virtio-blk, read one onto
        disk.
        """
        assert self.session is not None
        layout = storage_layout()
        disk = layout.boot_disk
        partition = f"{layout.boot_disk}p1"
        mark, phys = self._start_victim("dma")
        self.session.send(
            f"spawn /boot/examples/block_dma_probe dma {phys:x} {disk} {partition}"
        )
        if not self.session.expect_from(mark, b"[bdp] dma done", timeout_s=60):
            self.fail(f"the attacker never finished{self._tail()}")
        output = bytes(self.session.buf[mark:])
        for target in (disk, partition):
            name = target.encode()
            self.assertNotIn(
                b"[bdp] dma id=" + name + b" not found",
                output,
                f"{target} is not a block device here{self._tail()}",
            )
            refused = re.search(
                rb"\[bdp\] dma id=" + re.escape(name) + rb" refused rc=(-?\d+) (\S+)",
                output,
            )
            self.assertIsNotNone(
                refused,
                f"{target} accepted a block-buffer destination named by physical "
                f"address{self._tail()}",
            )
            self.assertEqual(
                refused.group(2),
                b"block_dev.DESTINATION_KIND",
                f"{target} refused with {refused.group(2)!r}, not "
                f"block_dev.DESTINATION_KIND{self._tail()}",
            )
        self.assertEqual(
            self._verdict(mark, "dma"),
            b"intact",
            f"a block server wrote into the victim's block buffer{self._tail()}",
        )


if __name__ == "__main__":
    unittest.main()
