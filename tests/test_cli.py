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

from qemu_test_framework import (
    QemuSession,
    default_config,
    guest_arch,
    requires_option,
    requires_package,
)

PS_HEADER = b"linmem(bytes) kstack(bytes) kmem(bytes)  mem(bytes) cpu(ticks) name"

# One `lsipc` endpoint line: id, owner pid, owner name, kind, queued, blocked
# receivers, select watch, refused sends, peer count.
LSIPC_LINE = re.compile(
    rb"^(\d+)\s+(\d+)\s+(\S+)\s+(msg|note)\s+(\d+)\s+(\d+)\s+(yes|no)\s+(\d+)\s+(\d+)\s*$",
    re.M,
)
# WASMOS_ERR_FS_NOT_FOUND: domain fs (4), code 5 (abi/errors.yaml), packed.
FS_NOT_FOUND = -((4 << 16) | 5)
CLI_SCRIPT = "/examples/probes/cli_script_smoke.rc"
CLI_SOURCE_SCRIPT = "/examples/probes/cli_source_smoke.rc"
CLI_TTY_WAIT_SCRIPT = "script /examples/probes/cli_tty_wait.rc"


class CliIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()
        cls.session.require_boot_mount()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _cmd_expect(self, cmd: str, needle: bytes, timeout_s: int = 20) -> None:
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        ok = self.session.expect_from(start, needle, timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Expected output not found for '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        ok = self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s)
        if not ok:
            self.fail(
                f"Prompt not found after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )

    def test_help_lists_commands(self):
        self._cmd_expect("help", b"commands:")

    def test_date_reads_the_rtc(self):
        """End-to-end over the RTC driver: `date` looks the service up, sends
        RTC_IPC_READ_REQ and formats the reply. This is the only client of that
        driver, so it is what proves its request path, not just that it starts.
        Asserted on the shape (a 4-digit year and a HH:MM:SS), since the value
        is whatever the host clock says."""
        self._cmd_expect("date", re.compile(rb"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}"))

    def test_date_set_reaches_the_clock(self):
        """`date set` goes through RTC_IPC_SET_REQ to the clock and the read
        after it comes back from the clock, not from the request: on x86_64 the
        CMOS registers, on aarch64 the PL031's load register (or the firmware
        clock, with WASMOS_RTC_EFI). The clock keeps running, so the seconds
        are only bounded. The host time read first is set back afterwards."""
        before = self.session.send_command("date", timeout_s=20)
        stamp = re.compile(rb"(\d{4}-\d{2}-\d{2}) (\d{2}:\d{2}:\d{2})")
        self.assertTrue(self.session.expect_from(before, stamp, timeout_s=20))
        host = stamp.search(bytes(self.session.buf[before:]))
        self._cmd_expect(
            "date set 2031-05-17 08:09:10", re.compile(rb"2031-05-17 08:09:1\d")
        )
        self._cmd_expect("date", re.compile(rb"2031-05-17 08:09:[1-5]\d"))
        restore = f"date set {host.group(1).decode()} {host.group(2).decode()}"
        self._cmd_expect(restore, host.group(1))

    def test_date_set_refuses_a_day_its_month_lacks(self):
        """February 29th of a common year passes `date`'s own field checks
        (days 1-31) and is refused by the driver, which checks the day against
        its month: the clock keeps the time it had."""
        self._cmd_expect("date set 2023-02-29 12:00:00", b"date: set failed")
        start = self.session.send_command("date", timeout_s=20)
        stamp = re.compile(rb"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}")
        self.assertTrue(self.session.expect_from(start, stamp, timeout_s=20))
        self.assertNotIn(
            b"2023-02-", stamp.search(bytes(self.session.buf[start:])).group(0)
        )

    def test_kmaps_dumps_page_tables(self):
        """Regression: 2026-08-31-warp-kmaps-stub. The WARP backend implemented
        kmap_dump/kmap_dump_all as no-op stubs returning 0, so `kmaps` printed
        "dumped" on the default (WARP) runtime while producing no dump at all --
        a diagnostic that reported success for work it never did. The page-table
        walk it performs is runtime-agnostic kernel state, so the stub cost the
        one runtime whose guests actually execute at CPL=3 against that root.
        Asserted on the dump reaching the log, not on the CLI's reply, since the
        reply was the part that was already (misleadingly) correct."""
        self._cmd_expect("kmaps", b"[paging] dump root=")

    def test_kmaps_all_dumps_every_context(self):
        """Companion to test_kmaps_dumps_page_tables for the all-contexts form,
        which was stubbed identically. The per-pid label is what makes the dump
        attributable, so it is what this asserts.

        Regression: 2026-08-31-wasm3-kmaps-trace-gated. Under wasm3 every label
        line sat inside trace_do(), which compiles out at the default
        WASMOS_TRACE=0, so the default build dumped page tables with nothing
        saying which process each belonged to -- and the label it would have
        printed with tracing on named its fields in a different order from
        WARP's, which no assertion on one shape can cover. Cost: the whole
        boot-and-init battery red on every wasm3_smp run."""
        self._cmd_expect("kmaps all", re.compile(rb"\[kmap\] pid=\d+ name="))

    def test_kmaps_all_reports_how_many_contexts_it_dumped(self):
        """Regression: 2026-08-31-kmaps-silent-empty-dump. Both backends skip
        every context they cannot resolve, silently, and used to return 0
        regardless -- so a dump that labelled NOTHING was indistinguishable from
        one that covered the system, and the CLI answered "dumped to kernel log"
        either way. That is the same defect class as the stub these tests were
        written for, one layer in. The count is what makes the difference
        observable, so a non-zero one is asserted rather than the bare marker."""
        self._cmd_expect(
            "kmaps all", re.compile(rb"\[kmap\] contexts end count=[1-9]\d*")
        )

    def test_ps_lists_processes(self):
        self._cmd_expect("ps", PS_HEADER)
        # ps itself runs while it reads the table; the services idle in a wait.
        self._cmd_expect(
            "ps",
            re.compile(
                rb"processes: \d+ \(run [1-9]\d*, ready \d+, blk [1-9]\d*, zmb \d+\)"
            ),
        )
        self._cmd_expect("ps", b"cli")
        self._cmd_expect("ps", b"fs-manager")

    def test_ps_tree_lists_hierarchy(self):
        self._cmd_expect("ps tree", b"tree:")
        self._cmd_expect("ps tree", b"cli (pid")
        self._cmd_expect("ps tree", b"fs-manager (pid")

    def test_ps_all_lists_table_and_tree(self):
        self._cmd_expect("ps all", PS_HEADER)
        self._cmd_expect("ps all", b"cli")
        self._cmd_expect("ps all", b"fs-manager")
        self._cmd_expect("ps all", b"tree:")
        self._cmd_expect("ps all", b"cli (pid")

    def _ps_row(self, args: str, name: str) -> dict:
        """The `ps` row of the process named `name`, keyed by header column."""
        start = self.session.send_command(f"ps {args}".strip(), timeout_s=20)
        if not self.session.expect_from(start, b"wamos> ", timeout_s=30):
            self.fail(f"ps did not finish.\n--- tail ---\n{self.session.tail()}\n")
        lines = (
            bytes(self.session.buf[start:])
            .decode("utf-8", errors="replace")
            .splitlines()
        )
        header = next(
            (line.split() for line in lines if line.split()[:2] == ["pid", "ppid"]),
            None,
        )
        if header is None:
            self.fail(f"ps printed no header.\n--- tail ---\n{self.session.tail()}\n")
        # "thr/live" is one column; every other header word is one column too.
        for line in lines:
            fields = line.split()
            if len(fields) == len(header) and fields[-1] == name:
                return dict(zip(header, fields))
        self.fail(
            f"ps printed no row for {name}.\n--- tail ---\n{self.session.tail()}\n"
        )

    def _spawn_holder(self) -> None:
        """One linmem_hold per QEMU session, whichever case asks first."""
        if getattr(self.session, "ps_holder_started", False):
            return
        start = self.session.send_command("spawn linmem_hold", timeout_s=20)
        if not self.session.expect_from(start, b"linmem-hold: holding", timeout_s=20):
            self.fail(
                f"linmem_hold did not start.\n--- tail ---\n{self.session.tail()}\n"
            )
        self.session.ps_holder_started = True

    def test_ps_reports_a_waiting_holders_memory(self):
        """Regression: #508 -- ps reported every process as running and no
        memory for a WARP process: the state came from the process-level word,
        which an event wait never changes, and the memory from placeholder
        regions identical for every process plus a wasm3 arena stubbed to 0
        under WARP. The midi service loading a 32 MB SoundFont moved nothing.

        linmem_hold grows its linear memory by 1 MiB, writes every page of it
        and parks in a receive for good, so its row has to read blocked, show at
        least that committed MiB of linear memory, and a total that is the sum
        of its parts."""
        self._spawn_holder()
        row = self._ps_row("", "linmem-hold")
        self.assertEqual(row["state"], "blk", f"a process parked in a receive: {row}")
        linmem = int(row["linmem(bytes)"])
        kstack = int(row["kstack(bytes)"])
        kmem = int(row["kmem(bytes)"])
        self.assertGreaterEqual(linmem, 1 << 20, f"the 1 MiB it grew is counted: {row}")
        self.assertGreater(
            kmem, 0, f"the runtime's allocations for it are counted: {row}"
        )
        self.assertEqual(int(row["mem(bytes)"]), linmem + kstack + kmem, f"{row}")

    def test_ps_human_prints_binary_units(self):
        self._spawn_holder()
        row = self._ps_row("--human", "linmem-hold")
        self.assertRegex(row["linmem"], r"^\d+(\.\d)?[MG]$", f"{row}")
        self.assertRegex(row["kstack"], r"^\d+(\.\d)?[KM]$", f"{row}")

    def test_ls_lists_root(self):
        self._cmd_expect("ls", b"boot")

    def test_cd_and_ls_apps(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd boot", b"/boot wamos>")
        self._cmd_expect("ls", b"startup.nsh")
        self._cmd_expect("cd /", b"/ wamos>")

    def test_cd_nested_services(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd wasmos", b"/wasmos wamos>")
        self._cmd_expect("cd system", b"/wasmos/system wamos>")
        self._cmd_expect("cd services", b"/wasmos/system/services wamos>")
        self._cmd_expect("ls", b"cli.wap")
        self._cmd_expect("cd /", b"/ wamos>")

    def test_cd_nested_drivers(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd wasmos", b"/wasmos wamos>")
        self._cmd_expect("cd system", b"/wasmos/system wamos>")
        self._cmd_expect("cd drivers", b"/wasmos/system/drivers wamos>")
        # The boot disk's driver, which every image installs: ATA on x86_64,
        # virtio-blk on aarch64 (a driver is installed only for its
        # architecture's hardware).
        disk_driver = b"ata.wap" if guest_arch() == "x86_64" else b"virtio_blk.wap"
        self._cmd_expect("ls", disk_driver)
        self._cmd_expect("cd /", b"/ wamos>")

    def test_initfs_nested_relative_cd(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd init", b"/init wamos>")
        self._cmd_expect("cd devmgr", b"/init/devmgr wamos>")
        self._cmd_expect("ls", b"rules")
        self._cmd_expect("cd rules", b"/init/devmgr/rules wamos>")
        self._cmd_expect("ls", b"default.rules")
        self._cmd_expect("cd /", b"/ wamos>")

    def test_initfs_cat_default_rules(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd init", b"/init wamos>")
        self._cmd_expect("cd devmgr", b"/init/devmgr wamos>")
        self._cmd_expect("cd rules", b"/init/devmgr/rules wamos>")
        # The boot disk's driver: ATA on x86_64, virtio-blk on aarch64.
        disk_driver = b"ata.wap" if guest_arch() == "x86_64" else b"virtio_blk.wap"
        self._cmd_expect(
            "cat default.rules", b'RUN+="system/drivers/' + disk_driver + b'"'
        )
        self._cmd_expect("cd /", b"/ wamos>")

    def test_cd_dot_and_dotdot(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("cd boot", b"/boot wamos>")
        self._cmd_expect("ls", b"startup.nsh")
        self._cmd_expect("cd ..", b"/ wamos>")

    def test_cat_startup(self):
        """`cat` a boot-volume file by relative name, from inside /boot.

        The `cd` is not incidental. This case named no directory at all, so what
        it resolved against was whatever the previously-run test happened to
        leave behind -- and a relative name now means the client's working
        directory, exactly. Stating the directory makes the case independent of
        test order, as every other case in this file already is.
        """
        self._cmd_expect("cd /boot", b"/boot wamos>")
        self._cmd_expect("cat startup.nsh", b"BOOTX64.EFI")
        self._cmd_expect("cd /", b"/ wamos>")

    def test_export_and_echo_variable(self):
        self._cmd_expect("export FOO=bar", b"wamos> ")
        self._cmd_expect("set FOO=bar", b"wamos> ")
        self._cmd_expect("echo ${FOO}", b"bar")
        self._cmd_expect("echo hello world", b"hello world")
        self._cmd_expect('echo "hi ${FOO}"', b"hi bar")
        self._cmd_expect("echo -- -n literal", b"-n literal")
        self._cmd_expect("set FOO=", b"wamos> ")
        self._cmd_expect("export FOO=", b"wamos> ")
        start = self.session.send_command("echo ${FOO}", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"\n", timeout_s=20), self.session.tail()
        )
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=20),
            self.session.tail(),
        )

    def _run(self, cmd: str, done: bytes = b"", timeout_s: int = 40) -> bytes:
        """Run `cmd` and return its output up to the next prompt; `done` must
        appear in it first."""
        start = self.session.send_command(cmd, timeout_s=timeout_s)
        if done and not self.session.expect_from(start, done, timeout_s=timeout_s):
            self.fail(
                f"'{cmd}' did not print {done!r}.\n--- tail ---\n{self.session.tail()}\n"
            )
        if not self.session.expect_from(start, b"wamos> ", timeout_s=timeout_s):
            self.fail(
                f"no prompt after '{cmd}'.\n--- tail ---\n{self.session.tail()}\n"
            )
        return bytes(self.session.buf[start:])

    def _assert_no_shell_blocked_in_a_receive(self, listing: bytes) -> None:
        shells = [line for line in LSIPC_LINE.findall(listing) if line[2] == b"cli"]
        self.assertTrue(
            shells, f"no endpoint of a shell is listed.\n{listing[-3000:]!r}"
        )
        blocked = [line for line in shells if int(line[5]) != 0]
        self.assertEqual(
            blocked,
            [],
            "a shell waits for its child in its event loop, parked on the loop's "
            "select set; a thread blocked in a receive on one endpoint serves "
            f"nothing else.\n{listing[-3000:]!r}",
        )

    def test_the_shell_serves_its_loop_while_a_foreground_child_runs(self):
        """Regression: #673

        `lsipc` runs as the shell's foreground child and lists the shell's own
        endpoints: none has a blocked receiver, because the shell awaits the
        child's exit as an event on its loop instead of blocking on the process
        manager's reply.
        """
        self._assert_no_shell_blocked_in_a_receive(self._run("lsipc"))

    @requires_package("/examples/probes/svc_exit.wap")
    def test_script_commands_run_through_the_shell_loop(self):
        """Regression: #673

        `script` runs each command of the fixture and returns to the prompt.
        While its `exec lsipc` child runs the shell is not blocked in a receive,
        and an `exec` that cannot start reports a named code, not a bare -1.
        `spawn` of a service continues at the service's READY; `exec` of one
        waits for its exit and reports its status. `wait-svc` waits for a name
        that is not registered and not for one that is.
        """
        start = self.session.send_command(f"script {CLI_SCRIPT}", timeout_s=60)
        seen = {}
        for marker in (
            b"[cli-rc] wait absent",
            b"[cli-rc] wait over",
            b"[cli-rc] wait bound",
            b"script ok",
            b"wamos> ",
        ):
            self.assertTrue(
                self.session.expect_from(start, marker, timeout_s=60),
                f"no {marker!r}.\n--- tail ---\n{self.session.tail()}\n",
            )
            seen[marker] = time.monotonic()
        out = bytes(self.session.buf[start:])
        tail = f"{out[-3000:]!r}"

        self.assertIn(b"[cli-rc] begin", out)
        self._assert_no_shell_blocked_in_a_receive(out)
        self.assertIn(b"[cli-rc] lsipc status=0", out, tail)
        self.assertIn(f"[cli-rc] missing status={FS_NOT_FOUND}".encode(), out, tail)

        # svc_exit prints "ready" as it becomes READY and "ending" before it
        # exits 7. The script's `spawn` line is passed once the first one is
        # ready; its `exec` line once the second one has ended, which is after
        # the first one has (both run for the same time).
        ready = out.find(b"svc_exit: ready")
        spawned = out.find(b"[cli-rc] spawned")
        status = out.find(b"[cli-rc] service status=")
        self.assertTrue(0 <= ready < spawned, f"spawn did not wait for READY.\n{tail}")
        self.assertEqual(
            out[:status].count(b"svc_exit: ending"),
            2,
            f"exec did not wait for the service's exit.\n{tail}",
        )
        self.assertIn(b"[cli-rc] service status=7\r", out, tail)

        # CLI_WAIT_SVC_MS is 5 s: an unregistered name holds the script for
        # about that long, a registered one not at all.
        absent = seen[b"[cli-rc] wait over"] - seen[b"[cli-rc] wait absent"]
        bound = seen[b"[cli-rc] wait bound"] - seen[b"[cli-rc] wait over"]
        self.assertGreater(absent, 3.0, f"wait-svc did not wait ({absent:.1f} s)")
        self.assertLess(bound, 3.0, f"wait-svc waited for a bound name ({bound:.1f} s)")

    def test_source_keeps_the_scripts_exports_and_script_does_not(self):
        """`script` runs on a child scope, so its export does not reach the
        shell; `source` runs on the shell's own, through the same loop-driven
        runner, and its export is the shell's afterwards.
        """
        out = self._run(f"script {CLI_SOURCE_SCRIPT}", done=b"script ok")
        self.assertIn(b"[cli-rc] sourced", out)
        self.assertIn(b"ran=.", self._run("echo ran=${CLI_RC_RAN}."))
        out = self._run(f"source {CLI_SOURCE_SCRIPT}", done=b"source ok")
        self.assertIn(b"[cli-rc] sourced", out)
        self.assertIn(b"ran=yes.", self._run("echo ran=${CLI_RC_RAN}."))
        self._run("export CLI_RC_RAN=")

    def test_foreground_exit_status_reaches_the_shell(self):
        """The prompt returns only after the foreground child has ended, and $?
        is the status the child's exit event carried.
        """
        out = self._run("lsipc 999999")
        self.assertIn(b"lsipc: no process 999999", out)
        self.assertIn(b"status=1.", self._run("echo status=${?}."))
        self._run("lsipc")
        self.assertIn(b"status=0.", self._run("echo status=${?}."))

    # Runs init_smoke, an initfs probe that WASMOS_BOOT_SELFTESTS leaves out.
    @requires_option("WASMOS_BOOT_SELFTESTS")
    def test_path_lookup_for_exec(self):
        self._cmd_expect("cd /", b"/ wamos>")
        self._cmd_expect("export PATH=/examples/probes", b"wamos> ")
        self._cmd_expect("init_smoke", b"init-smoke: init start")
        self._cmd_expect("export PATH=", b"wamos> ")
        self._cmd_expect("init_smoke", b"no such command found: init_smoke")
        # The default PATH does not fit a command line (CLI_LINE_MAX, 128
        # bytes): the rest of the class gets the system directories and the
        # probes, which is what it runs.
        self._cmd_expect(
            "export PATH=/wasmos/apps:/wasmos/system/services:/wasmos/system/drivers:"
            "/wasmos/system/utils:/examples/probes",
            b"wamos> ",
        )


class CliFileWaitTests(unittest.TestCase):
    """A session of its own: the case leaves the shell waiting for a read of
    /dev/tty that nothing answers, so the session is closed rather than
    halted from the shell."""

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()

    def test_the_shell_serves_its_loop_while_a_script_file_read_waits(self):
        """Regression: #673

        The fixture spawns `lsipc` and then `source`s /dev/tty, whose read is
        answered only when a key is typed. While the shell waits for that read,
        `lsipc` lists the shell's endpoints: none has a blocked receiver,
        because the shell reads script files through filesystem futures on its
        event loop, parked on the loop's select set, instead of blocking in a
        libc file call's receive.
        """
        start = self.session.send_command(CLI_TTY_WAIT_SCRIPT, timeout_s=60)
        for marker in (b"[cli-rc] tty wait", re.compile(rb"\d+ endpoint\(s\)")):
            self.assertTrue(
                self.session.expect_from(start, marker, timeout_s=60),
                f"no {marker!r}.\n--- tail ---\n{self.session.tail()}\n",
            )
        listing = bytes(self.session.buf[start:])
        shells = [line for line in LSIPC_LINE.findall(listing) if line[2] == b"cli"]
        self.assertTrue(
            shells, f"no endpoint of a shell is listed.\n{listing[-3000:]!r}"
        )
        blocked = [line for line in shells if int(line[5]) != 0]
        self.assertEqual(
            blocked,
            [],
            "a shell waiting for a script file's read is parked on its event "
            "loop's select set; a thread blocked in a receive on one endpoint "
            f"serves nothing else.\n{listing[-3000:]!r}",
        )
        self.assertTrue(
            any(line[6] == b"yes" for line in shells),
            f"no endpoint of the shell is in a select set.\n{listing[-3000:]!r}",
        )


class CliTtySourceTests(unittest.TestCase):
    """A session of its own: the shell is left sourcing /dev/tty, which never
    reaches end of file, so the session is closed rather than halted from the
    shell."""

    @classmethod
    def setUpClass(cls):
        cls.session = QemuSession(default_config(), timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.close()

    def _type_until_run(self, quoted: str, output: bytes) -> None:
        """Type `quoted` (an echo whose words are quoted apart) until `output`,
        the words joined, appears alone on a line. Only a line the script runs
        prints the joined form: a terminal echo of the typed text keeps the
        quotes. Typing again covers a line typed before the shell's read of
        /dev/tty was open, which /dev/tty does not deliver."""
        pattern = re.compile(rb"(?m)^" + re.escape(output) + rb"\r?$")
        start = self.session.mark()
        for _ in range(8):
            self.session.send(quoted)
            if self.session.expect_from(start, pattern, timeout_s=5):
                return
        self.fail(
            f"the shell never ran the typed line {quoted!r} of `source /dev/tty`."
            f"\n--- tail ---\n{self.session.tail()}\n"
        )

    def test_source_dev_tty_runs_each_typed_line(self):
        """Regression: #817

        `source /dev/tty` loaded /dev/tty whole before running it, and a
        terminal never reaches end of file, so the shell stayed in the script
        and ran nothing typed. The script runner takes a file's text as it
        arrives: each line typed on the terminal runs once it is complete, and
        the next one after it.
        """
        self.session.send_command("source /dev/tty", timeout_s=60)
        self._type_until_run('echo "tty""817"', b"tty817")
        self._type_until_run('echo "second""817"', b"second817")
        self.assertNotIn(
            b"source ok",
            bytes(self.session.buf[-4096:]),
            "the terminal has not ended, so neither has the script",
        )


if __name__ == "__main__":
    unittest.main()
