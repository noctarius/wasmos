"""sysfs at /sys: names its owners register, values they render on open.

sysfs holds names; the owner of each node renders its value when a reader
opens it (docs/architecture/40-sysfs.md). These cases drive the backend with
the test-only owner, examples/c/sysfs_probe, which registers /sys/test, and
check from the shell what a reader sees:

- sysfs is mounted at /sys, lists as fs-sysfs, serves /sys/version itself, and
  refuses every write,
- an owner's directory, leaves and links appear once it registers; a leaf is
  rendered at every open, never cached; a subtree outside the owner's
  entitlement is refused,
- a LISTED_DIR is listed and resolved by its owner, a link it names included,
- an owner's NODE_GONE fails the open, and an owner that does not answer fails
  it at the deadline, both named in the kernel log,
- an owner's unregister removes a node, and its death removes all of them,
- a restarted sysfs starts empty and the owner registers everything again,
- /dev links to the device nodes sysfs serves itself -- null, zero, urandom --
  which examples/c/dev_probe reads and writes (a shell cannot read a bounded
  amount of an endless stream); a restarted sysfs serves them again,
- device-manager registers /sys/devices from its records -- PCI functions,
  ACPI devices, block devices, volumes -- and renders each value from the
  record; it does so again for the sysfs restarted above,
- fs-manager registers /sys/mounts and the supervisor /sys/units from their
  tables, again for the restarted sysfs; a mount and its unit appear when
  mounted and go when unmounted, and a read of /sys/mounts, which fs-manager
  routes to sysfs, is rendered by fs-manager while it is pending,
- the process manager lists /sys/services, /sys/class and /sys/proc from its
  tables, again for the restarted sysfs; a class instance links to the service
  that provides it, a service whose owner has died is not listed although the
  name table keeps its name, and a process that has gone is not listed,
- an owner's STREAM is served by its owner: the probe's echo is told who
  opened it, a READ waits until something is written, a CLOSE reaches the
  owner and drops a READ still waiting -- the reader's unit killed mid-read --
  and the owner's death fails a waiting READ,
- vt serves /dev/tty: a write reaches the writer's own terminal, a process
  with no controlling terminal is refused, and a line typed on the terminal
  reaches both a /dev/tty reader and the shell.
- vt describes its slot table under /sys/tty, registered again for the
  restarted sysfs: the visible and serial-bound slots, and per slot its kind,
  geometry, input mode and the pid of its reader, the console's shell on the
  serial-bound slot (a pseudo slot's directory is tests/test_terminal.py's).

One session serves every case, in the order of their names: the later ones
build on what the earlier ones registered and removed.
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
PROBE = "/examples/probes/sysfs_probe.wap"
UNIT = "sysfs-probe"
DEV_PROBE = "/examples/probes/dev_probe.wap"
# The unit dev_probe reads the probe's echo stream as.
READER = "echo-reader"
# The unit dev_probe opens /dev/tty as: a service, with no terminal.
TTY_READER = "tty-reader"
SYSFS_UNIT = "fs_sysfs@/sys"
# A unit's directory under /sys/units: its name with '/' written %2F.
SYSFS_UNIT_DIR = "fs_sysfs@%2Fsys"
MNT = "/sysfsmnt"
MNT_UNIT_DIR = "fs_tmpfs@%2Fsysfsmnt"
HELLO = b"hello from sysfs-probe"
# WASMOS_ERR_FS_READ_ONLY as wasmos_strerror decodes it (abi/errors.yaml).
READ_ONLY_TEXT = b"the volume is mounted read-only"
# A PCI function's name under /sys/devices/pci (40-sysfs.md, "Stable names").
PCI_NAME = re.compile(rb"\b0000:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]\b")
# Red Hat's virtio vendor id: every QEMU machine the tests boot has a virtio
# PCI function (the boot disk, at least).
VIRTIO_VENDOR = b"0x1af4"


@requires_package(
    "system/drivers/fs_sysfs.wap",
    "/examples/probes/sysfs_probe.wap",
    "/examples/probes/dev_probe.wap",
)
class SysfsTest(unittest.TestCase):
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

    def _run(self, cmd: str, timeout_s: int = 30) -> bytes:
        """Send `cmd` and return what it printed before the next prompt, with
        line endings normalized to '\\n'."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if not self.session.expect_from(start, PROMPT, timeout_s=timeout_s):
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        out = bytes(self.session.buf[start:])
        cut = out.index(PROMPT)
        line_start = out.rfind(b"\n", 0, cut)
        return out[: line_start + 1 if line_start >= 0 else 0].replace(b"\r\n", b"\n")

    def _value(self, path: str) -> bytes:
        """What `cat path` printed, without the kernel log lines ("[name] ...")
        that share the console with it."""
        out = self._run(f"cat {path}")
        lines = [ln for ln in out.split(b"\n") if ln and not ln.startswith(b"[")]
        return b"\n".join(lines).strip()

    def _ls(self, path: str) -> bytes:
        """List `path`: the shell's ls lists the working directory."""
        self._run(f"cd {path}")
        out = self._run("ls")
        self._run("cd /")
        return out

    def _names(self, path: str) -> list:
        """The entries `ls` lists in `path`, without a directory's trailing
        slash or the kernel log lines that share the console."""
        return [
            tok.rstrip(b"/")
            for ln in self._ls(path).split(b"\n")
            if not ln.startswith(b"[")
            for tok in ln.split()
        ]

    def _mounts(self) -> dict:
        """/sys/mounts as {path: mount number}."""
        found = {}
        for n in self._names("/sys/mounts"):
            if n.isdigit():
                found[self._value(f"/sys/mounts/{n.decode()}/path")] = n.decode()
        return found

    def _until(self, what: str, check, timeout_s: float = 15) -> None:
        """Re-run `check` until it is true: a registration or an unregister
        reaches sysfs after the request that caused it has been answered."""
        deadline = time.time() + timeout_s
        while not check():
            if time.time() >= deadline:
                self.fail(f"never: {what}")
            time.sleep(0.5)

    def _syslog_wait(self, pattern: str, count: int = 1, timeout_s: float = 30) -> str:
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

    def _syslog_count(self, pattern: str) -> int:
        return len(re.findall(pattern, self.session.syslog_tail(1 << 20)))

    def _submit_probe(self) -> None:
        """Start the probe as a supervised unit that is not restarted, and wait
        until sysfs has accepted its tree."""
        trees = self._syslog_count(r"\[sysfs-probe\] tree ok 11")
        out = self._run(f"svc submit {UNIT} {PROBE} restart=never")
        self.assertIn(f"svc: {UNIT} accepted".encode(), out)
        self._syslog_wait(r"\[sysfs-probe\] tree ok 11", trees + 1)

    def test_1_mounted_with_its_own_node(self):
        """sysfs is mounted at /sys, named fs-sysfs, and serves version itself."""
        out = self._run("mount")
        self.assertRegex(out, rb"/sys\s.*fs-sysfs|fs-sysfs.*\s/sys", f"mount\n{out!r}")
        self.assertIn(b"version", self._ls("/sys"))
        self.assertEqual(self._value("/sys/version"), b"1")

    def test_2_every_write_is_refused(self):
        """The first version serves no write: a create, a directory, a link."""
        for cmd in ("mkdir /sys/x", "ln -s /sys/version /sys/v"):
            out = self._run(cmd)
            self.assertIn(READ_ONLY_TEXT, out, f"'{cmd}' was not refused\n{out!r}")
        self.assertNotIn(b"x", self._ls("/sys").split())

    def test_3_an_owner_registers_and_renders_at_every_open(self):
        """The probe's tree appears; each open asks the probe again; the subtree
        the entitlement table gives the supervisor is refused."""
        self._submit_probe()
        self._syslog_wait(r"\[sysfs-probe\] units refused sysfs\.NOT_ENTITLED at 0")
        listing = self._ls("/sys/test")
        for name in (b"hello", b"renders", b"gone", b"slow", b"drop", b"items"):
            self.assertIn(name, listing, f"ls /sys/test\n{listing!r}")
        self.assertIn(HELLO, self._run("cat /sys/test/hello"))
        first = int(self._value("/sys/test/renders"))
        second = int(self._value("/sys/test/renders"))
        self.assertGreater(second, first, "a value was served from a cache")

    def test_4_links_and_listed_directories(self):
        """A registered link leads into sysfs's own node; a LISTED_DIR is listed
        and resolved by its owner, a link among its children included."""
        self.assertEqual(self._value("/sys/test/version"), b"1")
        listing = self._ls("/sys/test/items")
        for name in (b"a", b"b", b"c", b"up"):
            self.assertIn(name, listing, f"ls /sys/test/items\n{listing!r}")
        self.assertIn(b"item b", self._run("cat /sys/test/items/b"))
        self.assertIn(HELLO, self._run("cat /sys/test/items/up"))
        self.assertIn(b"failed", self._run("cat /sys/test/items/nope"))

    def test_5_an_owner_refusal_and_an_owner_timeout_fail_the_open(self):
        """NODE_GONE from the owner fails the open at once; no answer fails it
        at the deadline. Neither is retried."""
        self.assertIn(b"failed", self._run("cat /sys/test/gone"))
        self._syslog_wait(
            r"\[fs-sysfs\] render for context \d+ failed: sysfs\.NODE_GONE"
        )
        began = time.time()
        self.assertIn(b"failed", self._run("cat /sys/test/slow", timeout_s=40))
        self.assertGreaterEqual(time.time() - began, 4.0, "the deadline came early")
        self._syslog_wait(
            r"\[fs-sysfs\] render for context \d+ failed: sysfs\.OWNER_TIMEOUT"
        )

    def test_6_an_unregister_removes_the_node(self):
        """Reading drop makes the probe unregister hello."""
        self.assertIn(b"dropped hello", self._run("cat /sys/test/drop"))
        self._syslog_wait(r"\[sysfs-probe\] unregister hello ok")
        self.assertIn(b"failed", self._run("cat /sys/test/hello"))
        self.assertNotIn(b"hello", self._ls("/sys/test"))

    def test_7_an_owners_death_removes_its_nodes(self):
        """Killing the probe sweeps everything it registered."""
        # Eleven registered, hello unregistered: ten go.
        swept = self._syslog_count(r"\[fs-sysfs\] swept 10 nodes")
        self._run(f"svc kill {UNIT}")
        self._syslog_wait(r"\[fs-sysfs\] swept 10 nodes", swept + 1)
        self.assertNotIn(b"test", self._ls("/sys"))
        self._run(f"svc retract {UNIT}")

    def test_8_a_restarted_sysfs_is_registered_again(self):
        """sysfs restarts empty; the probe sees the class added and registers
        its whole tree again."""
        self._submit_probe()
        self.assertIn(HELLO, self._run("cat /sys/test/hello"))
        replays = self._syslog_count(r"\[sysfs-probe\] sysfs added; registering again")
        trees = self._syslog_count(r"\[sysfs-probe\] tree ok 11")
        self._run(f"svc kill {SYSFS_UNIT}")
        self._syslog_wait(
            r"\[sysfs-probe\] sysfs added; registering again", replays + 1, 60
        )
        self._syslog_wait(r"\[sysfs-probe\] tree ok 11", trees + 1)
        self.assertIn(HELLO, self._run("cat /sys/test/hello"))

    def test_9_dev_links_to_the_built_in_device_nodes(self):
        """/dev lists sysfs's device streams; null reads empty, and dev_probe
        checks each node's contract, urandom's entropy included."""
        listing = self._ls("/dev")
        for name in (b"null", b"zero", b"urandom"):
            self.assertIn(name, listing, f"ls /dev\n{listing!r}")
        self.assertEqual(self._value("/dev/null"), b"")
        out = self._run("dev_probe", timeout_s=60)
        self.assertIn(b"dev-probe: ok", out, f"dev_probe\n{out!r}")

    def test_9b_device_manager_registers_its_records(self):
        """/sys/devices holds device-manager's pci, acpi, block and volume
        directories, registered again for the sysfs test_8 restarted; each PCI
        function's values are rendered from its record, a virtio function among
        them, and a block device reports its size."""
        devices = self._ls("/sys/devices")
        for name in (b"pci", b"acpi", b"block", b"volume", b"char"):
            self.assertIn(name, devices, f"ls /sys/devices\n{devices!r}")
        functions = PCI_NAME.findall(self._ls("/sys/devices/pci"))
        self.assertTrue(functions, "no PCI function under /sys/devices/pci")
        vendors = []
        for fn in functions:
            path = f"/sys/devices/pci/{fn.decode()}"
            vendor = self._value(f"{path}/vendor")
            self.assertRegex(vendor, rb"^0x[0-9a-f]{4}$", f"{path}/vendor")
            self.assertRegex(self._value(f"{path}/class"), rb"^0x[0-9a-f]{2}$", path)
            vendors.append(vendor)
        self.assertIn(VIRTIO_VENDOR, vendors, f"vendors {vendors!r}")
        blocks = [
            ln.strip().rstrip(b"/")
            for ln in self._ls("/sys/devices/block").split(b"\n")
            if ln.strip().startswith(b"block:")
        ]
        self.assertTrue(blocks, "no block device under /sys/devices/block")
        path = f"/sys/devices/block/{blocks[0].decode()}"
        self.assertRegex(self._value(f"{path}/size"), rb"^[1-9][0-9]*$", path)
        self.assertRegex(self._value(f"{path}/block_size"), rb"^[1-9][0-9]*$", path)

    def test_9c_fs_manager_and_the_supervisor_register_their_tables(self):
        """/sys/mounts and /sys/units, registered again for the sysfs test_8
        restarted: sysfs's own mount and unit agree on its pid, and the unit
        reads the kill test_8 ended its first instance with. A mount and its
        unit appear when mounted and go when unmounted, and a mount made again at
        the same path gets a new number."""
        self._until(
            "mounts and units under /sys",
            lambda: {b"mounts", b"units"} <= set(self._names("/sys")),
        )

        mounts = self._mounts()
        self.assertIn(b"/", mounts, f"mounts {mounts!r}")
        self.assertIn(b"/sys", mounts, f"mounts {mounts!r}")
        sys_mount = f"/sys/mounts/{mounts[b'/sys']}"
        self.assertEqual(self._value(f"{sys_mount}/type"), b"fs-sysfs")
        self.assertEqual(self._value(f"{sys_mount}/source"), b"")
        backend_pid = self._value(f"{sys_mount}/backend_pid")
        self.assertRegex(backend_pid, rb"^[1-9][0-9]*$", sys_mount)

        units = self._names("/sys/units")
        for name in (b"fs-manager", b"device-manager", SYSFS_UNIT_DIR.encode()):
            self.assertIn(name, units, f"ls /sys/units\n{units!r}")
        dm = "/sys/units/device-manager"
        self.assertIn(self._value(f"{dm}/state"), (b"running", b"stable"))
        self.assertEqual(self._value(f"{dm}/restart"), b"on-failure")
        self.assertRegex(self._value(f"{dm}/pid"), rb"^[1-9][0-9]*$", dm)
        self.assertEqual(self._value(f"{dm}/exit"), b"none")
        sysfs_unit = f"/sys/units/{SYSFS_UNIT_DIR}"
        self.assertEqual(self._value(f"{sysfs_unit}/pid"), backend_pid)
        self.assertRegex(
            self._value(f"{sysfs_unit}/exit"), rb"^killed -?[0-9]+$", sysfs_unit
        )

        out = self._run(f"mount -t tmpfs {MNT}", timeout_s=40)
        self.assertIn(b"mount: mounted", out, out)
        self._until(f"{MNT} under /sys/mounts", lambda: MNT.encode() in self._mounts())
        number = self._mounts()[MNT.encode()]
        self.assertEqual(self._value(f"/sys/mounts/{number}/type"), b"fs-tmpfs")
        self._until(
            f"{MNT_UNIT_DIR} under /sys/units",
            lambda: MNT_UNIT_DIR.encode() in self._names("/sys/units"),
        )
        out = self._run(f"umount {MNT}", timeout_s=40)
        self.assertIn(f"umount: {MNT} unmounted".encode(), out, out)
        self._until(
            f"mount {number} gone from /sys/mounts",
            lambda: number.encode() not in self._names("/sys/mounts"),
        )
        self.assertIn(b"failed", self._run(f"cat /sys/mounts/{number}/path"))
        self._until(
            f"{MNT_UNIT_DIR} gone from /sys/units",
            lambda: MNT_UNIT_DIR.encode() not in self._names("/sys/units"),
        )

        # The same path mounted again is a new mount with a new number: a
        # number is never given twice, so a token of the old mount names
        # nothing.
        out = self._run(f"mount -t tmpfs {MNT}", timeout_s=40)
        self.assertIn(b"mount: mounted", out, out)
        self._until(
            f"{MNT} under /sys/mounts again", lambda: MNT.encode() in self._mounts()
        )
        again = self._mounts()[MNT.encode()]
        self.assertNotEqual(again, number, "a mount number was given twice")
        out = self._run(f"umount {MNT}", timeout_s=40)
        self.assertIn(f"umount: {MNT} unmounted".encode(), out, out)

    def test_9d_the_process_manager_lists_services_classes_and_processes(self):
        """/sys/services, /sys/class and /sys/proc, registered again for the
        sysfs test_8 restarted and listed by the process manager on demand: a
        service's values agree with the supervisor's unit, a class instance
        links to its service, a process reads its name, state, runtime, host,
        memory and endpoints, and a killed service and its process drop out."""
        self._until(
            "services, class and proc under /sys",
            lambda: {b"services", b"class", b"proc"} <= set(self._names("/sys")),
        )

        services = self._names("/sys/services")
        for name in (b"fs.vfs", b"supervisor", b"devmgr.inv", b"sysfs", b"sysfs.test"):
            self.assertIn(name, services, f"ls /sys/services\n{services!r}")
        # A name holding a path is one component, '/' written %2F.
        self.assertIn(b"sysfs%2Fsys", services, f"ls /sys/services\n{services!r}")
        fs_pid = self._value("/sys/services/fs.vfs/pid")
        self.assertEqual(fs_pid, self._value("/sys/units/fs-manager/pid"))
        fs_ep = self._value("/sys/services/fs.vfs/endpoint")
        self.assertRegex(fs_ep, rb"^[1-9][0-9]*$")
        sysfs_pid = self._value(f"/sys/units/{SYSFS_UNIT_DIR}/pid")
        self.assertEqual(self._value("/sys/services/sysfs/pid"), sysfs_pid)
        # The restarted sysfs's instance need not be 0: the old one's may not
        # have been retired when the new one registered.
        provided = self._value("/sys/services/sysfs/classes").split()
        instances = [c.split(b"/")[1] for c in provided if c.startswith(b"sysfs/")]
        self.assertEqual(len(instances), 1, f"classes of sysfs {provided!r}")
        instance = instances[0].decode()

        classes = self._names("/sys/class")
        for name in (b"sysfs", b"block", b"fs.backend"):
            self.assertIn(name, classes, f"ls /sys/class\n{classes!r}")
        listing = self._ls("/sys/class/sysfs")
        self.assertIn(
            f"{instance}@ -> ../../services/sysfs".encode(),
            listing,
            f"ls /sys/class/sysfs\n{listing!r}",
        )
        # The instance is a link into services/: reading through it reads the
        # service that provides the class.
        self.assertEqual(self._value(f"/sys/class/sysfs/{instance}/pid"), sysfs_pid)
        self.assertIn(b"failed", self._run("cat /sys/class/nosuch/0/pid"))

        self.assertIn(fs_pid, self._names("/sys/proc"))
        proc = f"/sys/proc/{fs_pid.decode()}"
        self.assertEqual(
            set(self._names(proc)),
            {
                b"name",
                b"state",
                b"runtime",
                b"memory",
                b"ipc",
                b"ring",
                b"host",
                b"dispatches",
            },
        )
        self.assertEqual(self._value(f"{proc}/name"), b"fs-manager")
        self.assertIn(self._value(f"{proc}/state"), (b"blocked", b"ready", b"running"))
        self.assertRegex(self._value(f"{proc}/runtime"), rb"^[A-Z0-9]+$")
        self.assertRegex(self._value(f"{proc}/memory"), rb"^[1-9][0-9]*$")
        self.assertIn(fs_ep, self._value(f"{proc}/ipc").split())
        # fs-manager is a WASM service: its guest code runs under WARP, in
        # ring 3. Spawned from its own package rather than through a broker
        # (Regression: #1265), WARP is also the host that runs it.
        self.assertEqual(self._value(f"{proc}/runtime"), b"WARP")
        self.assertEqual(self._value(f"{proc}/host"), b"WARP")
        self.assertEqual(self._value(f"{proc}/ring"), b"3")
        not_found = r"\[fs-sysfs\] lookup for context \d+ failed: fs\.NOT_FOUND"
        quiet = self._syslog_count(not_found)
        for bad in ("4294967295", "0" + fs_pid.decode(), "x"):
            self.assertIn(b"failed", self._run(f"cat /sys/proc/{bad}/name"))
        self.assertIn(b"failed", self._run("cat /sys/services/nosuch/pid"))
        # A name a listed directory does not hold is an answer, not an owner
        # failure: the kernel log stays quiet. The probe's NODE_GONE render,
        # logged after those lookups, shows the log has caught up.
        gone = self._syslog_count(
            r"\[fs-sysfs\] render for context \d+ failed: sysfs\.NODE_GONE"
        )
        self.assertIn(b"failed", self._run("cat /sys/test/gone"))
        self._syslog_wait(
            r"\[fs-sysfs\] render for context \d+ failed: sysfs\.NODE_GONE", gone + 1
        )
        self.assertEqual(
            self._syslog_count(not_found), quiet, "a plain not-found was logged"
        )

        # The probe test_8 started registered sysfs.test. The name table keeps
        # a name after its owner dies; services/ lists only live owners.
        probe_pid = self._value("/sys/services/sysfs.test/pid")
        self.assertIn(probe_pid, self._names("/sys/proc"))
        self._run(f"svc kill {UNIT}")
        self._until(
            "sysfs.test gone from /sys/services",
            lambda: b"sysfs.test" not in self._names("/sys/services"),
        )
        self.assertIn(b"failed", self._run("cat /sys/services/sysfs.test/pid"))
        # proc/ lists a zombie, as ps does, until it is reaped.
        self._until(
            f"pid {probe_pid.decode()} gone from /sys/proc or a zombie",
            lambda: probe_pid not in self._names("/sys/proc")
            or self._value(f"/sys/proc/{probe_pid.decode()}/state") == b"zombie",
        )
        self._run(f"svc retract {UNIT}")

    def test_9e_an_owners_stream_is_served_by_its_owner(self):
        """The probe's echo stream (40-sysfs.md, "Owner Streams"): dev_probe
        reads it as a supervised unit, whose output is kernel log, and writes
        it from the shell."""
        self._submit_probe()
        self.assertEqual(self._value("/sys/test/echo_open"), b"0")

        # A READ with nothing written waits: the reader stays open.
        got = self._syslog_count(r"dev-probe: echo-read got hello")
        failed = self._syslog_count(r"dev-probe: echo-read failed")
        out = self._run(f"svc submit {READER} {DEV_PROBE} restart=never -- echo-read")
        self.assertIn(f"svc: {READER} accepted".encode(), out)
        self._until(
            "the reader's echo open", lambda: self._value("/sys/test/echo_open") == b"1"
        )
        # The owner was told who opened it: the reader, by its context, which
        # is its pid.
        opener = self._value("/sys/test/echo_opener")
        self.assertEqual(opener, self._value(f"/sys/units/{READER}/pid"))
        self.assertEqual(self._value(f"/sys/proc/{opener.decode()}/name"), b"dev-probe")
        # Regression: #1290 -- the reader never announced READY, so the
        # supervisor killed it ready_timeout_ms (10 s) after the submit, and the
        # write below found no reader whenever the commands between the submit
        # and the write took longer than that (CI runs 52843124399,
        # 52969801750). A reader whose stream is open is READY.
        up = (b"running", b"stable")
        self._until(
            "the reader's READY",
            lambda: self._value(f"/sys/units/{READER}/state") in up,
        )
        time.sleep(1)
        self.assertEqual(
            self._value("/sys/test/echo_open"), b"1", "the READ did not wait"
        )
        self.assertEqual(
            self._syslog_count(r"dev-probe: echo-read failed"),
            failed,
            "the READ failed",
        )

        # A WRITE answers the waiting READ with its bytes.
        out = self._run("dev_probe echo-write hello")
        self.assertIn(b"dev-probe: echo-write ok", out, f"echo-write\n{out!r}")
        self._syslog_wait(r"dev-probe: echo-read got hello", got + 1)
        self._until("both closed", lambda: self._value("/sys/test/echo_open") == b"0")
        self._run(f"svc retract {READER}")

        # The reader killed while its READ waits: fs-manager closes what it
        # left open, sysfs fails the READ and tells the owner, which counts the
        # close.
        self._run(f"svc submit {READER} {DEV_PROBE} restart=never -- echo-read")
        self._until(
            "the second reader's open",
            lambda: self._value("/sys/test/echo_open") == b"1",
        )
        self._run(f"svc kill {READER}")
        self._until(
            "the killed reader's close",
            lambda: self._value("/sys/test/echo_open") == b"0",
        )
        self._run(f"svc retract {READER}")
        # The owner dropped the READ it held: the next write waits for the next
        # reader instead of being handed to the dead one.
        again = self._syslog_count(r"dev-probe: echo-read got again")
        out = self._run("dev_probe echo-write again")
        self.assertIn(b"dev-probe: echo-write ok", out, f"echo-write\n{out!r}")
        self._run(f"svc submit {READER} {DEV_PROBE} restart=never -- echo-read")
        self._syslog_wait(r"dev-probe: echo-read got again", again + 1)
        self._until(
            "the reader closed", lambda: self._value("/sys/test/echo_open") == b"0"
        )
        self._run(f"svc retract {READER}")

        # The owner killed while a READ waits: the READ fails.
        failed = self._syslog_count(r"dev-probe: echo-read failed")
        self._run(f"svc submit {READER} {DEV_PROBE} restart=never -- echo-read")
        self._until(
            "the third reader's open",
            lambda: self._value("/sys/test/echo_open") == b"1",
        )
        self._run(f"svc kill {UNIT}")
        self._syslog_wait(r"dev-probe: echo-read failed", failed + 1)
        self._run(f"svc retract {READER}")
        self._run(f"svc retract {UNIT}")

    def test_9f_vt_serves_dev_tty(self):
        """/dev/tty (40-sysfs.md, "`tty`"): vt's STREAM, bound to the opener's
        controlling slot. dev_probe runs from the shell, on the serial-bound
        slot the test types into."""
        self._until(
            "vt registered devices/char/tty",
            lambda: b"tty" in self._names("/sys/devices/char"),
        )

        # A write goes to the writer's own terminal: the serial console.
        out = self._run("dev_probe tty-write marker")
        self.assertIn(b"tty-out:marker", out, f"tty-write\n{out!r}")
        self.assertIn(b"dev-probe: tty-write ok", out, f"tty-write\n{out!r}")

        # A supervised unit has no controlling slot: its open is refused.
        refused = self._syslog_count(r"dev-probe: tty-read open FAILED")
        out = self._run(
            f"svc submit {TTY_READER} {DEV_PROBE} restart=never -- tty-read"
        )
        self.assertIn(f"svc: {TTY_READER} accepted".encode(), out)
        self._syslog_wait(r"dev-probe: tty-read open FAILED", refused + 1)
        self._run(f"svc retract {TTY_READER}")

        # A line typed after the open reaches the reader, and the shell's copy
        # of it runs as a command: "dupok" alone on a line is the shell's echo
        # output, not the echoed command or the reader's report.
        start = self.session.send_command("dev_probe tty-read", timeout_s=30)
        self.assertTrue(
            self.session.expect_from(
                start, b"dev-probe: tty-read waiting", timeout_s=30
            ),
            f"the reader never opened /dev/tty\n{self.session.tail()}",
        )
        typed = len(self.session.buf)
        self.session.send("echo dupok")
        self.assertTrue(
            self.session.expect_from(
                typed, b"dev-probe: tty-read got echo dupok", timeout_s=30
            ),
            f"the reader never got the line\n{self.session.tail()}",
        )
        self.assertTrue(
            self.session.expect_from(typed, re.compile(rb"\ndupok\r?\n"), timeout_s=30),
            f"the shell never ran its copy\n{self.session.tail()}",
        )
        self.assertTrue(self.session.expect_from(typed, PROMPT, timeout_s=30))

    def test_9g_vt_describes_its_slots(self):
        """/sys/tty (40-sysfs.md, "`tty/`"), registered again for the sysfs
        test_8 restarted: the serial console the test types into is vt-1, the
        serial-bound slot, and its reader is the shell answering here. The
        visible slot is the desktop's vt-0 once the compositor has switched to
        it, vt-1 before."""
        self._until(
            "vt registered tty",
            lambda: {b"0", b"1", b"2", b"3", b"visible", b"serial"}
            <= set(self._names("/sys/tty")),
        )
        self.assertIn(self._value("/sys/tty/visible"), (b"0", b"1"))
        self.assertEqual(self._value("/sys/tty/serial"), b"1")
        self.assertEqual(self._value("/sys/tty/0/kind"), b"gui")
        # The GUI slot has no text grid, so no geometry.
        self.assertEqual(set(self._names("/sys/tty/0")), {b"kind", b"mode", b"shell"})
        for n in ("1", "2", "3"):
            self.assertEqual(self._value(f"/sys/tty/{n}/kind"), b"text", n)
        slot = "/sys/tty/1"
        self.assertEqual(
            set(self._names(slot)), {b"kind", b"cols", b"rows", b"mode", b"shell"}
        )
        self.assertRegex(self._value(f"{slot}/cols"), rb"^[1-9][0-9]*$")
        self.assertRegex(self._value(f"{slot}/rows"), rb"^[1-9][0-9]*$")
        self.assertRegex(self._value(f"{slot}/mode"), rb"^(cooked|raw), echo (on|off)$")
        shell = self._value(f"{slot}/shell")
        self.assertRegex(shell, rb"^[1-9][0-9]*$", f"{slot}/shell")
        # The shell is the cli process `ps` lists under that pid.
        listing = self._run("ps")
        self.assertRegex(
            listing, rb"(?m)^\s*%s\s.*\scli\r?$" % shell, f"ps\n{listing!r}"
        )
        # A slot that does not exist has no directory.
        self.assertIn(b"failed", self._run("cat /sys/tty/4000/kind"))


if __name__ == "__main__":
    unittest.main()
