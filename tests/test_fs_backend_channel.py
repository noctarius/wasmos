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
# abi/errors.yaml: the transport status WASMOS_NOMEM.
WASMOS_NOMEM = -6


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


if __name__ == "__main__":
    unittest.main()
