"""fs-manager serves completion channels (docs/architecture/33-completion-
ports.md, "First User: fs-manager", "How fs-manager serves channels").

examples/c/fsc_probe opens channels to fs.vfs as an ordinary process; its
modes are described in its header. One session, the methods run by name:

- a: the FS_IPC_* requests of the channel protocol against the tmpfs at
  /home/user -- inline, slice and attached results and their boundary, a WRITE
  from the record and one from an attached buffer at an offset, reply words,
  READDIR cursors, CHDIR and READLINK RESULT_TOO_LARGE with the cwd unchanged,
  per-descriptor order (READ, READ, SEEK, READ), a CLOSE behind a deferred
  head, more requests than the per-context bound, BAD_REQUEST and BAD_FD;
- b: sysfs streams: two waiting READs on two streams do not stop the same
  client's feeding WRITE, a second READ on a stream is FS_BUSY, and a CLOSE
  fails its descriptor's waiting READ;
- c: a channel closed with a READ forwarded to a backend is acknowledged only
  after that READ completed: the attached range it targets already holds the
  file's bytes when the acknowledgement ends the request;
- d: two channel clients keep the /user and /wasmos backends busy past every
  bound and a plain-IPC client floods fs-manager's service endpoint with
  FS_IPC_* requests, every one refused fs.NOT_AUTHORIZED, while
  process-manager spawns by path from /wasmos and from /user and a third
  channel client are served; no channel flood request fails;
- e: a client exits with READs and OPENs in flight, and the next client's
  channel is not completed by their late answers;
- f: of two processes' MOUNTs both resolving at once, the one that reaches
  placement while fs-manager places the other is refused MOUNT_PENDING
  (abi/errors.yaml), final; the other, whose backend never registers, is
  answered NOT_READY at fs-manager's mount deadline;
- g: an FS_IPC_* request sent to fs-manager as plain IPC by a process other
  than the process manager is refused fs.NOT_AUTHORIZED (doc 33, "Plain
  IPC");
- h: a send naming the process manager's endpoint as its source, the one
  thing fs-manager tells the process manager by, is refused by the kernel
  and never reaches fs-manager;
- i: of UNMOUNTs one process sends at once, one that arrives while its earlier
  one still resolves its path is refused fs.MOUNT_PENDING: one resolving
  lookup per process (doc 33, "Plain IPC");
- j: a process that never drains its endpoint and keeps sending fs-manager
  FSMGR_IPC_* requests it refuses at intake costs fs-manager one send per
  answer: a spawn by path from /wasmos (the process manager's module reads)
  and another client's STATs are served about as fast as without it
  (Regression: #1233);
- z: /user unmounts afterwards: no descriptor was left open by an OPEN whose
  client was gone when it was answered.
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
PROBE = "/examples/probes/fsc_probe"
PROBE_WAP = "/examples/probes/fsc_probe.wap"
SYSFS_PROBE = "/examples/probes/sysfs_probe.wap"
SYSFS_UNIT = "sysfs-probe"
USER_COPY = "/user/fscb.wap"
STOP = "/home/user/fscstop"
STALL_STOP = "/home/user/fscstall"
STAT_RUNS = 40
PROTO_STEPS = [
    "open",
    "winline",
    "wattached",
    "seek",
    "rinline",
    "rslice",
    "rattached",
    "boundary",
    "stat",
    "statmissing",
    "ordered",
    "closebehind",
    "burst",
    "chdir",
    "chdirbig",
    "readdir",
    "readdirslice",
    "readlink",
    "readpath",
    "badreq",
    "close",
]


@requires_package("/examples/probes/fsc_probe.wap", "/examples/probes/sysfs_probe.wap")
class FsChannelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            try:
                cls.session.send("halt")
            except BrokenPipeError:
                pass
            cls.session.close()

    def _run(self, cmd: str, timeout_s: int = 60) -> bytes:
        """Run a shell command and return what it printed up to the prompt."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        return bytes(self.session.buf[start:])

    def _syslog_wait(self, pattern: str, count: int = 1, timeout_s: float = 60) -> str:
        """The kernel log once `pattern` (a regex) matches `count` times."""
        deadline = time.time() + timeout_s
        while time.time() < deadline:
            log = self.session.syslog_tail(1 << 20)
            if len(re.findall(pattern, log)) >= count:
                return log
            time.sleep(0.25)
        self.fail(
            f"kernel log never matched {pattern!r} x{count}.\n"
            f"--- log ---\n{self.session.syslog_tail(8192)}\n"
        )

    def _steps_ok(self, out: bytes, steps: list) -> None:
        for step in steps:
            line = re.search(
                rb"\[fsc\] " + step.encode() + rb" status=\S+ (\S+)\r?\n", out
            )
            self.assertIsNotNone(
                line, f"no line for step {step}\n{out.decode(errors='replace')}"
            )
            self.assertEqual(
                line.group(1),
                b"ok",
                f"step {step}: {line.group(0).decode(errors='replace')}",
            )
        self.assertIn(b"[fsc] done ok", out)

    def _proto(self) -> None:
        start = self.session.send_command(f"{PROBE} proto /home/user", timeout_s=60)
        if not self.session.expect_from(
            start, re.compile(rb"\[fsc\] done \w+\r?\n"), timeout_s=90
        ):
            self.fail(
                f"the probe did not finish\n--- tail ---\n{self.session.tail()}\n"
            )
        self._steps_ok(bytes(self.session.buf[start:]), PROTO_STEPS)

    def test_a_the_channel_protocol_against_tmpfs(self):
        self._proto()

    def test_b_sysfs_streams(self):
        trees = len(
            re.findall(r"\[sysfs-probe\] tree ok", self.session.syslog_tail(1 << 20))
        )
        out = self._run(f"svc submit {SYSFS_UNIT} {SYSFS_PROBE} restart=never")
        self.assertIn(f"svc: {SYSFS_UNIT} accepted".encode(), out)
        self._syslog_wait(r"\[sysfs-probe\] tree ok", trees + 1)
        try:
            start = self.session.send_command(f"{PROBE} stream", timeout_s=60)
            if not self.session.expect_from(
                start, re.compile(rb"\[fsc\] done \w+\r?\n"), timeout_s=60
            ):
                self.fail(
                    f"the stream mode did not finish\n--- tail ---\n{self.session.tail()}\n"
                )
            self._steps_ok(
                bytes(self.session.buf[start:]), ["streambusy", "feed", "streamclose"]
            )
        finally:
            self._run(f"svc kill {SYSFS_UNIT}")
            self._run(f"svc retract {SYSFS_UNIT}")

    def test_c_a_close_is_acknowledged_after_a_forwarded_read(self):
        out = self._run(f"{PROBE} closeread {PROBE_WAP}")
        m = re.search(rb"\[fsc\] closeread read=(\S+) range=(\w+) close=(\S+)", out)
        self.assertIsNotNone(m, out.decode(errors="replace"))
        # The library ends a request with an attached range at the close's
        # acknowledgement (doc 33, "Closing"), with CLOSED.
        self.assertEqual(m.group(1), b"chan.CLOSED", m.group(0))
        self.assertEqual(m.group(2), b"match", m.group(0))
        self.assertEqual(m.group(3), b"ok", m.group(0))

    def test_d_floods_leave_spawns_and_other_clients_served(self):
        out = self._run(f"{PROBE} copy {PROBE_WAP} {USER_COPY}")
        self.assertRegex(
            out, rb"\[fsc\] copy bytes=\d+ ok", out.decode(errors="replace")
        )
        log = self.session.syslog_tail(1 << 20)
        before = {
            tag: len(re.findall(rf"\[fsc\] (?:ipc)?flood tag={tag} running", log))
            for tag in ("u", "b", "i")
        }
        floods = {
            "fscu": f"flood {USER_COPY} u {STOP}",
            "fscb": f"flood {PROBE_WAP} b {STOP}",
            "fsci": f"ipcflood {USER_COPY} 24 i {STOP}",
        }
        for unit, args in floods.items():
            out = self._run(f"svc submit {unit} {PROBE_WAP} restart=never -- {args}")
            self.assertIn(f"svc: {unit} accepted".encode(), out)
        try:
            for tag in ("u", "b", "i"):
                self._syslog_wait(
                    rf"\[fsc\] (?:ipc)?flood tag={tag} running", before[tag] + 1
                )
            # Spawns by path from /wasmos and from /user while the floods run.
            self._proto()
            out = self._run(f"{USER_COPY} copy {PROBE_WAP} /home/user/fscb2.wap")
            self.assertRegex(
                out, rb"\[fsc\] copy bytes=\d+ ok", out.decode(errors="replace")
            )
            log = self.session.syslog_tail(1 << 20)
            for tag in ("u", "b", "i"):
                self.assertNotRegex(
                    log,
                    rf"\[fsc\] (?:ipc)?flood tag={tag} done",
                    f"{tag} stopped early",
                )
        finally:
            self._run(f"mkdir {STOP}")
        for tag in ("u", "b"):
            log = self._syslog_wait(rf"\[fsc\] flood tag={tag} done", 1)
            m = re.findall(
                rf"\[fsc\] flood tag={tag} done reads=(\d+) failed=(\d+)", log
            )[-1]
            self.assertGreater(int(m[0]), 0, f"flood {tag}: no reads")
            self.assertEqual(int(m[1]), 0, f"flood {tag}: {m[1]} requests failed")
        log = self._syslog_wait(r"\[fsc\] ipcflood tag=i done", 1)
        m = re.findall(
            r"\[fsc\] ipcflood tag=i done rounds=(\d+) refused=(\d+) other=(\d+)",
            log,
        )[-1]
        self.assertGreater(int(m[1]), 0, "ipcflood: nothing refused")
        self.assertEqual(
            int(m[2]), 0, f"ipcflood: {m[2]} answers were not NOT_AUTHORIZED"
        )
        for unit in floods:
            self._run(f"svc retract {unit}")

    def test_e_a_client_exits_with_requests_in_flight(self):
        out = self._run(f"{PROBE} exit {PROBE_WAP}")
        self.assertIn(b"[fsc] exit submitted 32", out, out.decode(errors="replace"))
        self._proto()

    def test_f_a_mount_while_another_is_placed_is_pending(self):
        # fs-manager places one mount at a time. Two processes MOUNT, so the
        # per-process bound on resolving lookups refuses neither. The probe's
        # MOUNT is queued first and its path runs through 32 links; its
        # peer's, one STAT long, is placed meanwhile, on a disk nothing
        # serves, so its backend never registers and the placement holds
        # until fs-manager's 15 s mount deadline answers it NOT_READY. The
        # probe's MOUNT reaches placement inside that window and is refused
        # MOUNT_PENDING there.
        out = self._run(
            f"{PROBE} mount2 {PROBE_WAP} /home/user/fscm1 /home/user/fscm2",
            timeout_s=90,
        )
        line = re.search(rb"\[fsc\] mount2 first=(\S+) second=(\S+)\r?\n", out)
        self.assertIsNotNone(line, out.decode(errors="replace"))
        self.assertEqual(
            line.group(1), b"fs.MOUNT_PENDING", line.group(0).decode(errors="replace")
        )
        self.assertEqual(
            line.group(2), b"fs.NOT_READY", line.group(0).decode(errors="replace")
        )

    def _ipc_refused(self, forge: bool, expected: bytes) -> None:
        args = f"{PROBE_WAP} forge" if forge else PROBE_WAP
        out = self._run(f"{PROBE} ipcrefused {args}")
        line = re.search(rb"\[fsc\] ipcrefused forged=(\d) status=(\S+)\r?\n", out)
        self.assertIsNotNone(line, out.decode(errors="replace"))
        self.assertEqual(line.group(1), b"1" if forge else b"0", line.group(0))
        self.assertEqual(
            line.group(2),
            expected,
            f"a plain-IPC STAT was let through: {line.group(0).decode(errors='replace')}",
        )

    def test_i_one_resolving_lookup_per_process(self):
        # fs-manager holds one MOUNT or UNMOUNT resolving STAT per process at a
        # time: of UNMOUNTs sent at once, one that arrives while the probe's
        # earlier one resolves is refused MOUNT_PENDING, and every other finds
        # no mount at the path.
        out = self._run(f"{PROBE} resolveflood /examples/probes 16 32", timeout_s=120)
        line = re.search(
            rb"\[fsc\] resolveflood rounds=(\d+) pending=(\d+) nobackend=(\d+) "
            rb"other=(\d+)\r?\n",
            out,
        )
        self.assertIsNotNone(line, out.decode(errors="replace"))
        summary = line.group(0).decode(errors="replace")
        self.assertGreater(int(line.group(2)), 0, summary)
        self.assertEqual(int(line.group(4)), 0, summary)

    def test_g_a_plain_ipc_fs_request_is_not_authorized(self):
        self._ipc_refused(forge=False, expected=b"fs.NOT_AUTHORIZED")

    def test_h_a_request_sent_as_the_process_manager_is_refused(self):
        self._ipc_refused(forge=True, expected=b"DENIED")

    def _stat_latency(self) -> tuple:
        """Spawn the probe by path and time STAT_RUNS STATs of /examples/probes:
        (the command's wall-clock seconds, the probe's total_ms)."""
        began = time.monotonic()
        out = self._run(
            f"{PROBE} statlatency /examples/probes {STAT_RUNS}", timeout_s=120
        )
        wall = time.monotonic() - began
        line = re.search(
            rb"\[fsc\] statlatency count=(\d+) failed=(\d+) total_ms=(\d+) "
            rb"max_ms=(\d+)\r?\n",
            out,
        )
        self.assertIsNotNone(
            line,
            "the spawn by path or its STATs were not served:\n"
            + out.decode(errors="replace"),
        )
        self.assertEqual(int(line.group(2)), 0, line.group(0).decode(errors="replace"))
        return wall, int(line.group(3))

    def test_j_a_client_that_never_drains_stalls_nobody(self):
        # Regression: #1233 -- fs-manager answered a plain-IPC FSMGR_IPC_*
        # request with a send it retried up to 8192 times, yielding between
        # tries, while the client's endpoint stayed full. A process that never
        # drained its endpoint and kept sending requests refused at intake (no
        # record, so no cap) held fs-manager for that long per answer, and
        # every other client and the process manager's spawns waited behind
        # it. A process other than the process manager is answered with one
        # send: an answer that finds its endpoint full is lost, never
        # fs-manager's time.
        base_wall, base_ms = self._stat_latency()
        log = self.session.syslog_tail(1 << 20)
        before = len(re.findall(r"\[fsc\] replystall tag=s running", log))
        before_done = len(re.findall(r"\[fsc\] replystall tag=s done", log))
        out = self._run(
            f"svc submit fscs {PROBE_WAP} restart=never -- replystall s {STALL_STOP}"
        )
        self.assertIn(b"svc: fscs accepted", out)
        # The probe removes STALL_STOP once it has stopped, so a rerun in the
        # same session starts without it.
        try:
            self._syslog_wait(
                r"\[fsc\] replystall tag=s running", before + 1, timeout_s=180
            )
            stall_wall, stall_ms = self._stat_latency()
            log = self.session.syslog_tail(1 << 20)
            self.assertEqual(
                len(re.findall(r"\[fsc\] replystall tag=s done", log)),
                before_done,
                "stopped early",
            )
        finally:
            try:
                self._run(f"mkdir {STALL_STOP}", timeout_s=120)
                self._syslog_wait(
                    r"\[fsc\] replystall tag=s done", before_done + 1, timeout_s=120
                )
            finally:
                self._run("svc retract fscs")
        summary = (
            f"baseline: {base_wall:.2f} s wall, {base_ms} ms of STATs; "
            f"stalled: {stall_wall:.2f} s wall, {stall_ms} ms of STATs"
        )
        print(f"[test] replystall {summary}")
        # The spawn by path and the STATs ride fs-manager's turns; 8192 yields
        # an answer, eight answers a turn, put whole seconds between them.
        self.assertLess(stall_ms, 4 * base_ms + 2000, summary)
        self.assertLess(stall_wall, 4 * base_wall + 5, summary)

    def test_z_user_unmounts_after_the_exited_clients(self):
        out = self._run(f"{PROBE} exit {USER_COPY}")
        self.assertIn(b"[fsc] exit submitted 32", out, out.decode(errors="replace"))
        self._proto()
        out = self._run("umount /user", timeout_s=40)
        self.assertIn(b"umount: /user unmounted", out, out.decode(errors="replace"))


if __name__ == "__main__":
    unittest.main()
