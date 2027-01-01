"""An fs backend admits a stranger's channel and serves it nothing but
BACKEND_INFO.

docs/architecture/33-completion-ports.md, "The backend link", "What a backend
believes, and from whom": every filesystem backend serves fs-manager's
requests on the channels it is offered, and on nothing else. Its channel
endpoint is found through the public `fs.backend` class, so any process may
offer it one. A context other than fs-manager's (the `fs.vfs` holder's) is
admitted from a shared pool of two channels; its BACKEND_INFO is answered and
names nobody, and every other request of the backend protocol completes
FS_NOT_AUTHORIZED (#690).

examples/c/fsb_probe plays such a process. It finds a backend by its class
instance, opens a channel with the libsys client library and runs one case,
printing what it observed on one "[fsb] ..." line. For each of fs-init
(instance FSMGR_BACKEND_INSTANCE(FSMGR_BACKEND_PSEUDO, 0) = 0x200), the root
tmpfs (the FNV-1a 32 fingerprint of "/"), sysfs (that of "/sys"), the FAT
volume at /boot (that of "/boot") and the WFS volume at /wfs (that of "/wfs"):
- BACKEND_INFO answers the backend's kind, type and mount name;
- every opcode from FS_IPC_OPEN_REQ up to BACKEND_INFO, and the UNMOUNT
  SHUTDOWN, completes FS_NOT_AUTHORIZED, and a BACKEND_INFO after them is
  still answered;
- the probe's third channel is refused WASMOS_NOMEM, and its end frees its
  places: the next probe is admitted to the pool again;
- an FS_IPC_* request sent to the backend as a plain-IPC message is answered
  once, WASMOS_ERR_FS_UNSUPPORTED: no backend serves fs requests on IPC.
An FSMGR_IPC_* administration opcode completes WASMOS_ERR_CHAN_BAD_REQUEST
from anyone.

A channel can be offered to a backend as soon as it registers in the class,
before it has answered fs-manager's first BACKEND_INFO: the probe subscribes
to the class, /wfs is mounted again, and the probe opens a channel on the
volume's ADD. The open completes and BACKEND_INFO is answered on it.

What the backends serve fs-manager on a channel is covered by host tests
(tests/unit/test_fs_backend_trust.c and the backends' own) until fs-manager
talks to every backend over channels, when the filesystem batteries cover it.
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

from qemu_test_framework import (
    QemuSession,
    default_config,
    requires_package,
    wfs_block_id,
)

PROMPT = b"wamos> "
PROBE = "/examples/probes/fsb_probe"
# fs-init's fs.backend class instance: FSMGR_BACKEND_INSTANCE(PSEUDO=2, 0).
FS_INIT = "200"
# abi/constants.yaml: FSMGR_BACKEND_PSEUDO, FS_TYPE_INITFS.
KIND_PSEUDO = 2
TYPE_INITFS = 3
# abi/constants.yaml: FS_TYPE_TMPFS.
TYPE_TMPFS = 4
# abi/errors.yaml: the transport status WASMOS_NOMEM.
WASMOS_NOMEM = -6
# The refusal of an FS_IPC_* request (abi/opcodes.yaml).
FS_IPC_ERROR = 0x4FF


def fnv1a32(text: str) -> int:
    """The fs.backend instance of a tmpfs mounted at `text` (driver.zig,
    fingerprint)."""
    h = 2166136261
    for c in text.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return h


# The root tmpfs's and sysfs's fs.backend class instances.
TMPFS_ROOT = f"{fnv1a32('/'):x}"
SYSFS = f"{fnv1a32('/sys'):x}"
# abi/constants.yaml: FS_TYPE_SYSFS.
TYPE_SYSFS = 5
# The FAT volume at /boot: wasmos_driver_abi.h FSMGR_BACKEND_BLOCK,
# abi/constants.yaml FS_TYPE_FAT.
FAT_BOOT = f"{fnv1a32('/boot'):x}"
KIND_BLOCK = 1
TYPE_FAT = 1
# The WFS volume at /wfs (a device-manager rule mounts it, with a tmpfs at
# /wfs/nested inside it): abi/constants.yaml FS_TYPE_WFS.
WFS = f"{fnv1a32('/wfs'):x}"
TYPE_WFS = 2
# Requests the refuse case asks: FS_IPC_OPEN_REQ (0x400) up to
# FSMGR_IPC_BACKEND_INFO_REQ (0x420), and the UNMOUNT SHUTDOWN.
REFUSE_ASKED = 0x20 + 1


@requires_package("/examples/probes/fsb_probe.wap")
class FsBackendChannelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _run(self, cmd: str, timeout_s: int = 40) -> bytes:
        """Run a shell command and return what it printed up to the prompt."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        return bytes(self.session.buf[start:])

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

    def _info(self, instance: str, kind: int, fstype: int, name: bytes) -> None:
        f = self._fields(self._probe(f"info {instance}"))
        self.assertEqual(f[b"status"], b"ok")
        self.assertEqual(int(f[b"kind"]), kind)
        self.assertEqual(int(f[b"type"]), fstype)
        self.assertEqual(f[b"name"], name)

    def _refuses(self, instance: str) -> None:
        f = self._fields(self._probe(f"refuse {instance}"))
        self.assertEqual(int(f[b"asked"]), REFUSE_ASKED)
        self.assertEqual(
            int(f[b"refused"]),
            REFUSE_ASKED,
            f"every request is FS_NOT_AUTHORIZED (first other: {f[b'other']!r})",
        )
        self.assertEqual(f[b"info"], b"ok", "BACKEND_INFO is still answered")

    def _ipc_refused(self, instance: str) -> None:
        f = self._fields(self._probe(f"ipcstat {instance}"))
        self.assertEqual(int(f[b"type"], 16), FS_IPC_ERROR, f"answered {f!r}")
        self.assertEqual(f[b"status"], b"fs.UNSUPPORTED")
        self.assertEqual(int(f[b"answers"]), 1, "answered exactly once")

    def _pool(self, instance: str) -> None:
        for attempt in range(2):
            f = self._fields(self._probe(f"pool {instance}"))
            self.assertEqual(int(f[b"first"]), 0, f"attempt {attempt}")
            self.assertEqual(int(f[b"second"]), 0, f"attempt {attempt}")
            self.assertEqual(int(f[b"third"]), WASMOS_NOMEM, f"attempt {attempt}")

    def test_fs_init_answers_backend_info(self):
        self._info(FS_INIT, KIND_PSEUDO, TYPE_INITFS, b"init")

    def test_fs_init_refuses_every_fs_request_from_a_stranger(self):
        self._refuses(FS_INIT)

    def test_an_administration_opcode_is_a_bad_request(self):
        f = self._fields(self._probe(f"badreq {FS_INIT}"))
        self.assertIn(b"BAD_REQUEST", f[b"status"])

    def test_fs_init_admits_a_stranger_from_the_pool(self):
        self._pool(FS_INIT)

    def test_fs_init_refuses_a_plain_ipc_fs_request(self):
        self._ipc_refused(FS_INIT)

    def test_tmpfs_answers_backend_info(self):
        self._info(TMPFS_ROOT, KIND_PSEUDO, TYPE_TMPFS, b"/")

    def test_tmpfs_refuses_every_fs_request_from_a_stranger(self):
        self._refuses(TMPFS_ROOT)

    def test_tmpfs_admits_a_stranger_from_the_pool(self):
        self._pool(TMPFS_ROOT)

    def test_tmpfs_refuses_a_plain_ipc_fs_request(self):
        self._ipc_refused(TMPFS_ROOT)

    def test_sysfs_answers_backend_info(self):
        self._info(SYSFS, KIND_PSEUDO, TYPE_SYSFS, b"/sys")

    def test_sysfs_refuses_every_fs_request_from_a_stranger(self):
        self._refuses(SYSFS)

    def test_sysfs_admits_a_stranger_from_the_pool(self):
        self._pool(SYSFS)

    def test_sysfs_refuses_a_plain_ipc_fs_request(self):
        self._ipc_refused(SYSFS)

    def test_fat_answers_backend_info(self):
        self._info(FAT_BOOT, KIND_BLOCK, TYPE_FAT, b"/boot")

    def test_fat_refuses_every_fs_request_from_a_stranger(self):
        self._refuses(FAT_BOOT)

    def test_fat_admits_a_stranger_from_the_pool(self):
        self._pool(FAT_BOOT)

    def test_fat_refuses_a_plain_ipc_fs_request(self):
        self._ipc_refused(FAT_BOOT)

    def test_wfs_answers_backend_info(self):
        self._info(WFS, KIND_BLOCK, TYPE_WFS, b"/wfs")

    def test_wfs_refuses_every_fs_request_from_a_stranger(self):
        self._refuses(WFS)

    def test_wfs_admits_a_stranger_from_the_pool(self):
        self._pool(WFS)

    def test_wfs_refuses_a_plain_ipc_fs_request(self):
        self._ipc_refused(WFS)

    def test_wfs_serves_a_channel_opened_at_its_registration(self):
        """The offer arrives while WFS may not have answered fs-manager yet.

        WFS's serving loop takes offers from its first turn, so a channel
        offered at the class ADD is admitted (from the pool, once `fs.vfs`
        resolves) and its BACKEND_INFO answered; a bring-up loop that took
        only fs-manager's IPC BACKEND_INFO would consume the offer and drop
        it, and the open would end at its deadline.
        """
        self.assertIn(b"unmounted", self._run("umount /wfs/nested"))
        self.assertIn(b"unmounted", self._run("umount /wfs"))
        try:
            start = self.session.send_command(
                f"spawn {PROBE} early {WFS}", timeout_s=30
            )
            self.assertTrue(
                self.session.expect_from(start, b"[fsb] subscribed", timeout_s=30),
                f"the probe did not subscribe\n--- tail ---\n{self.session.tail()}\n",
            )
            out = self._run(f"mount -t wfs /wfs {wfs_block_id()}")
            self.assertIn(b"mount: mounted", out, f"/wfs mounted again\n{out!r}")
            # The whole line, through its end: its front can arrive before its
            # fields.
            line = re.compile(rb"\[fsb\] early (status=[^\r\n]*)\r?\n")
            self.assertTrue(
                self.session.expect_from(start, line, timeout_s=30),
                f"no answer on the early channel\n--- tail ---\n{self.session.tail()}\n",
            )
            m = line.search(bytes(self.session.buf[start:]))
            f = self._fields(m.group(1))
            self.assertEqual(f[b"status"], b"ok")
            self.assertEqual(int(f[b"kind"]), KIND_BLOCK)
            self.assertEqual(int(f[b"type"]), TYPE_WFS)
            self.assertEqual(f[b"name"], b"/wfs")
        finally:
            self._run(f"mount -t wfs /wfs {wfs_block_id()}")
            self._run("mount -t tmpfs /wfs/nested")


if __name__ == "__main__":
    unittest.main()
