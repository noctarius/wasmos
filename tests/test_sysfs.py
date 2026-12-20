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
  record; it does so again for the sysfs restarted above.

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
PROBE = "/boot/apps/sysfs_probe.wap"
UNIT = "sysfs-probe"
SYSFS_UNIT = "fs_sysfs@/sys"
HELLO = b"hello from sysfs-probe"
# WASMOS_ERR_FS_READ_ONLY as wasmos_strerror decodes it (abi/errors.yaml).
READ_ONLY_TEXT = b"the volume is mounted read-only"
# A PCI function's name under /sys/devices/pci (40-sysfs.md, "Stable names").
PCI_NAME = re.compile(rb"\b0000:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]\b")
# Red Hat's virtio vendor id: every QEMU machine the tests boot has a virtio
# PCI function (the boot disk, at least).
VIRTIO_VENDOR = b"0x1af4"


@requires_package(
    "system/drivers/fs_sysfs.wap", "apps/sysfs_probe.wap", "apps/dev_probe.wap"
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
        trees = self._syslog_count(r"\[sysfs-probe\] tree ok 8")
        out = self._run(f"svc submit {UNIT} {PROBE} restart=never")
        self.assertIn(f"svc: {UNIT} accepted".encode(), out)
        self._syslog_wait(r"\[sysfs-probe\] tree ok 8", trees + 1)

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
        self.assertNotIn(b"units", self._ls("/sys"))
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
        # Eight registered, hello unregistered: seven go.
        swept = self._syslog_count(r"\[fs-sysfs\] swept 7 nodes")
        self._run(f"svc kill {UNIT}")
        self._syslog_wait(r"\[fs-sysfs\] swept 7 nodes", swept + 1)
        self.assertNotIn(b"test", self._ls("/sys"))
        self._run(f"svc retract {UNIT}")

    def test_8_a_restarted_sysfs_is_registered_again(self):
        """sysfs restarts empty; the probe sees the class added and registers
        its whole tree again."""
        self._submit_probe()
        self.assertIn(HELLO, self._run("cat /sys/test/hello"))
        replays = self._syslog_count(r"\[sysfs-probe\] sysfs added; registering again")
        trees = self._syslog_count(r"\[sysfs-probe\] tree ok 8")
        self._run(f"svc kill {SYSFS_UNIT}")
        self._syslog_wait(
            r"\[sysfs-probe\] sysfs added; registering again", replays + 1, 60
        )
        self._syslog_wait(r"\[sysfs-probe\] tree ok 8", trees + 1)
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


if __name__ == "__main__":
    unittest.main()
