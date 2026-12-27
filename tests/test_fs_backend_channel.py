"""An fs backend serves the backend protocol on a completion channel.

docs/architecture/33-completion-ports.md, "The backend link", "What a backend
believes, and from whom" and "The backend protocol": every filesystem backend
serves fs-manager's requests on channels it is offered, beside its plain IPC
path. Its channel endpoint is found through the public `fs.backend` class, so
any process may offer it one; a context other than fs-manager's is admitted
from a shared pool of two channels and believed in nothing.

examples/c/fsb_probe plays such a process. It finds a backend by its class
instance, opens a channel with the libsys client library and runs one case,
printing what it observed on one "[fsb] ..." line.

fs-init (instance FSMGR_BACKEND_INSTANCE(FSMGR_BACKEND_PSEUDO, 0) = 0x200)
serves the boot image:
- BACKEND_INFO answers kind PSEUDO, type INITFS and the mount name "init" as
  its result;
- a READ reads result_max bytes and no more; the same bytes arrive inline and
  in an attached buffer at a non-zero offset, and nothing of that buffer
  outside the range is written;
- READDIR in chunks smaller than the directory continues from reply[3] and
  gives the same listing inline and attached;
- an FSMGR_IPC_* administration opcode completes WASMOS_ERR_CHAN_BAD_REQUEST;
- the probe's third channel is refused WASMOS_NOMEM, and its end frees its
  places: the next probe is admitted to the pool again.

The root tmpfs (instance: the FNV-1a 32 fingerprint of its mount path "/")
serves writes and the namespace:
- BACKEND_INFO answers kind PSEUDO, type TMPFS and the mount name "/";
- a WRITE takes its bytes inline after the record or from a buffer the client
  lent READ, at the record's data_offset, and a READ gives them all back into
  an attached range;
- a walk that meets a link completes WASMOS_ERR_FS_SYMLINK_REDIRECT with the
  target as its result: the one failed status that carries a result;
- a RENAME of an open file is a final FS_BUSY;
- an UNMOUNT from a context that does not own the mount completes
  FS_NOT_AUTHORIZED, and the backend serves on.

sysfs (instance: the fingerprint of "/sys") serves owner streams and
snapshots, with examples/c/sysfs_probe registering /sys/test:
- on its echo stream, a READ waits; a second READ on the descriptor is a
  final FS_BUSY; a WRITE passes the waiting READ, which completes inline with
  the written bytes; a WRITE from a buffer the probe lent and a READ into an
  attached range at an offset move the next bytes, through sysfs's own data
  buffer;
- the opener_context the probe claimed is not believed: echo_opener, read as
  a snapshot into an attached range at another offset, says 0;
- nothing of the attached buffer outside the two ranges is written;
- the probe, which is not fs-manager, is admitted from the pool of two.
"""

import os
import re
import sys
import time
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SCRIPTS = os.path.join(ROOT, "scripts")
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
if SCRIPTS not in sys.path:
    sys.path.insert(0, SCRIPTS)

from qemu_test_framework import QemuSession, default_config, requires_package

PROMPT = b"wamos> "
PROBE = "/boot/examples/fsb_probe"
# fs-init's fs.backend class instance: FSMGR_BACKEND_INSTANCE(PSEUDO=2, 0).
FS_INIT = "200"
# A file and a directory of the boot image, mount-relative. The directory
# lists more than one 64-byte chunk.
INIT_FILE = "system/drivers/fs_init.wap"
INIT_DIR = "system/drivers"
# abi/constants.yaml: FSMGR_BACKEND_PSEUDO, FS_TYPE_INITFS.
KIND_PSEUDO = 2
TYPE_INITFS = 3
# abi/constants.yaml: FS_TYPE_TMPFS.
TYPE_TMPFS = 4
# abi/errors.yaml: the transport status WASMOS_NOMEM.
WASMOS_NOMEM = -6


def fnv1a32(text: str) -> int:
    """The fs.backend instance of a tmpfs mounted at `text` (driver.zig,
    fingerprint)."""
    h = 2166136261
    for c in text.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h


# sysfs's fs.backend class instance, and the test owner that registers
# /sys/test there (tests/test_sysfs.py).
SYSFS = f"{fnv1a32('/sys'):x}"
SYSFS_PROBE = "/boot/examples/sysfs_probe.wap"
SYSFS_PROBE_UNIT = "sysfs-probe"

# The root tmpfs's fs.backend class instance.
TMPFS_ROOT = f"{fnv1a32('/'):x}"
# What the write case writes: "inline-bytes:" inline, then 300 bytes from the
# probe's buffer.
WRITE_INLINE = 13
WRITE_BUFFER = 300


@requires_package("examples/fsb_probe.wap")
class FsBackendChannelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _probe(self, args: str, timeout_s: int = 30) -> bytes:
        """Run the probe and return its "[fsb] <case> ..." line."""
        cmd = f"{PROBE} {args}"
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        case = args.split()[0].encode()
        m = re.search(rb"\[fsb\] " + case + rb" ([^\r\n]*)", out)
        if not m:
            self.fail(f"No '[fsb] {case.decode()}' line for '{cmd}':\n{out!r}")
        return m.group(1)

    @staticmethod
    def _fields(line: bytes) -> dict:
        return dict(kv.split(b"=", 1) for kv in line.split() if b"=" in kv)

    def test_backend_info_names_the_mount(self):
        f = self._fields(self._probe(f"info {FS_INIT}"))
        self.assertEqual(f[b"status"], b"ok")
        self.assertEqual(int(f[b"kind"]), KIND_PSEUDO)
        self.assertEqual(int(f[b"type"]), TYPE_INITFS)
        self.assertEqual(f[b"name"], b"init")

    def test_a_read_fills_its_target_and_nothing_else(self):
        f = self._fields(self._probe(f"read {FS_INIT} {INIT_FILE}"))
        self.assertEqual(int(f[b"inline"]), 48, "an inline READ reads result_max bytes")
        self.assertEqual(
            int(f[b"attached"]), 200, "an attached READ reads its range's capacity"
        )
        self.assertEqual(f[b"match"], b"1", "inline and attached bytes agree")
        self.assertEqual(f[b"before"], b"1", "nothing before the range is written")
        self.assertEqual(f[b"after"], b"1", "nothing after the bytes read is written")

    def test_readdir_continues_from_its_cursor(self):
        f = self._fields(self._probe(f"readdir {FS_INIT} {INIT_DIR}"))
        self.assertGreater(int(f[b"inline-chunks"]), 1, "the listing took chunks")
        self.assertGreater(int(f[b"attached-chunks"]), 1, "in both targets")
        self.assertGreater(int(f[b"entries"]), 1)
        self.assertEqual(f[b"same"], b"1", "inline and attached listings agree")
        self.assertEqual(f[b"before"], b"1", "nothing before the range is written")

    def test_an_administration_opcode_is_a_bad_request(self):
        f = self._fields(self._probe(f"badreq {FS_INIT}"))
        self.assertIn(b"BAD_REQUEST", f[b"status"])

    def test_the_shared_pool_holds_two_channels(self):
        for attempt in range(2):
            f = self._fields(self._probe(f"pool {FS_INIT}"))
            self.assertEqual(int(f[b"first"]), 0, f"attempt {attempt}")
            self.assertEqual(int(f[b"second"]), 0, f"attempt {attempt}")
            self.assertEqual(int(f[b"third"]), WASMOS_NOMEM, f"attempt {attempt}")

    def test_tmpfs_backend_info_names_the_mount(self):
        f = self._fields(self._probe(f"info {TMPFS_ROOT}"))
        self.assertEqual(f[b"status"], b"ok")
        self.assertEqual(int(f[b"kind"]), KIND_PSEUDO)
        self.assertEqual(int(f[b"type"]), TYPE_TMPFS)
        self.assertEqual(f[b"name"], b"/")

    def test_tmpfs_writes_inline_and_from_a_lent_buffer(self):
        f = self._fields(self._probe(f"write {TMPFS_ROOT} /fsb-write.txt"))
        self.assertEqual(
            int(f[b"inline"]), WRITE_INLINE, "the inline WRITE wrote it all"
        )
        self.assertEqual(
            int(f[b"buffer"]), WRITE_BUFFER, "the buffer WRITE wrote from data_offset"
        )
        self.assertEqual(int(f[b"read"]), WRITE_INLINE + WRITE_BUFFER)
        self.assertEqual(f[b"same"], b"1", "the READ gives back both writes in order")
        self.assertEqual(f[b"before"], b"1", "nothing before the range is written")
        self.assertEqual(f[b"after"], b"1", "nothing after the bytes read is written")

    def test_tmpfs_redirects_a_walk_through_a_link(self):
        f = self._fields(self._probe(f"symlink {TMPFS_ROOT} /fsb-link"))
        self.assertIn(b"SYMLINK_REDIRECT", f[b"status"])
        self.assertEqual(int(f[b"length"]), len("/boot"))
        self.assertEqual(f[b"target"], b"/boot", "the target is the result")

    def test_tmpfs_refuses_to_rename_an_open_file(self):
        f = self._fields(self._probe(f"rename {TMPFS_ROOT} /fsb-rename.txt"))
        self.assertIn(b"BUSY", f[b"status"])

    def test_tmpfs_refuses_an_unmount_from_a_stranger(self):
        f = self._fields(self._probe(f"unmount {TMPFS_ROOT}"))
        self.assertIn(b"NOT_AUTHORIZED", f[b"status"])
        self.assertEqual(f[b"then"], b"ok", "the backend serves on")

    def _sysfs_probe(self) -> None:
        """Start the test owner once, and wait until sysfs has its tree."""
        if getattr(type(self), "_sysfs_probe_up", False):
            return
        out = self.session.send_command(
            f"svc submit {SYSFS_PROBE_UNIT} {SYSFS_PROBE} restart=never", timeout_s=30
        )
        if not self.session.expect_from(out, PROMPT, timeout_s=30):
            self.fail(f"svc submit did not return.\n{self.session.tail()}")
        deadline = time.time() + 30
        while "[sysfs-probe] tree ok 11" not in self.session.syslog_tail(1 << 20):
            if time.time() >= deadline:
                self.fail("the sysfs probe never registered its tree")
            time.sleep(0.25)
        type(self)._sysfs_probe_up = True

    def test_sysfs_serves_an_owner_stream_and_a_snapshot(self):
        self._sysfs_probe()
        f = self._fields(self._probe(f"stream {SYSFS} /test/echo"))
        self.assertIn(b"BUSY", f[b"busy"], "a second READ on the stream is refused")
        self.assertEqual(int(f[b"write"]), len("ping-one"))
        self.assertEqual(f[b"first"], b"ping-one", "the WRITE passed the waiting READ")
        self.assertEqual(int(f[b"lent"]), len("ping-two"))
        self.assertEqual(
            f[b"second"], b"ping-two", "the attached READ took the lent WRITE"
        )
        self.assertEqual(f[b"opener"], b"0", "the claimed opener was not believed")
        self.assertEqual(
            f[b"before"], b"1", "nothing before the first range is written"
        )
        self.assertEqual(f[b"between"], b"1", "nothing between the ranges is written")
        self.assertEqual(f[b"after"], b"1", "nothing after the snapshot is written")

    def test_sysfs_admits_a_stranger_from_the_pool(self):
        f = self._fields(self._probe(f"pool {SYSFS}"))
        self.assertEqual(int(f[b"first"]), 0)
        self.assertEqual(int(f[b"second"]), 0)
        self.assertEqual(int(f[b"third"]), WASMOS_NOMEM)


if __name__ == "__main__":
    unittest.main()
