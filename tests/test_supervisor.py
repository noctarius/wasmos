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
    requires_package,
    GuestRestarted,
    QemuSession,
    build_config_enabled,
    default_config,
    guest_arch,
    requires_arch,
)

PROBE = "/wasmos/examples/sv_probe.wap"
# The exit status of a process whose entry trapped: the packed
# app_entry.TRAPPED (abi/errors.yaml), -((domain << 16) | code).
APP_ENTRY_TRAPPED = -((43 << 16) | 4)
# The supervised clock driver's unit: device-manager names it after the package
# and the device's window (the CMOS ports on x86_64, the PL031's MMIO on aarch64).
RTC_UNIT = {"x86_64": "rtc@acpi:0070", "aarch64": "pl031@acpi:9010000"}


def _syslog_wait(session, needle: str, timeout_s: float) -> str:
    """The captured kernel log once it contains `needle`, or '' at the deadline."""
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        log = session.syslog_tail(1 << 20)
        if needle in log:
            return log
        time.sleep(0.25)
    return ""


def _syslog_wait_count(session, needle: str, count: int, timeout_s: float) -> str:
    """The COM2 kernel log once `needle` occurs `count` times, or ''."""
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        log = session.syslog_tail(1 << 20)
        if log.count(needle) >= count:
            return log
        time.sleep(0.25)
    return ""


def _svc(test, session, args: str) -> str:
    """Runs `svc <args>` and returns what it printed before the next prompt."""
    start = session.send_command(f"svc {args}", timeout_s=20)
    if not session.expect_from(start, b"wamos> ", timeout_s=30):
        test.fail(f"no prompt after svc {args}.\n--- tail ---\n{session.tail()}\n")
    out = session.buf[start:].decode("utf-8", errors="replace")
    return out[: out.rfind("wamos> ")]


# One `svc list` row: UNIT, STATE, PID and RESTARTS (both always numbers), then
# LAST. The console is shared, so another process's output can land between
# rows; a line is a row only when it has this shape, not because it has five
# words.
_LIST_ROW = re.compile(r"^\S+ +[a-z]+ +[0-9]+ +[0-9]+ +\S")


def _table_rows(out: str) -> tuple:
    """The header and the row lines of a `svc list` table in `out`."""
    table = out[out.index("UNIT") :].splitlines()
    return table[0], [line for line in table[1:] if _LIST_ROW.match(line)]


def _list_rows(test, session) -> dict:
    """`svc list` as {unit: [state, pid, restarts, last...]}."""
    out = _svc(test, session, "list")
    if "UNIT" not in out:
        test.fail(f"svc list printed no table.\n--- output ---\n{out}\n")
    _, lines = _table_rows(out)
    return {cols[0]: cols[1:] for cols in (line.split() for line in lines)}


def _submit(test, session, spec: str, prompt: bool = True) -> None:
    """Submit a unit and wait for the supervisor to accept it, then for the CLI's
    next prompt. A caller whose unit halts or reboots the system as soon as it
    is up passes prompt=False: the halt can overtake that prompt."""
    start = session.send_command(f"svc submit {spec}", timeout_s=20)
    unit = spec.split()[0]
    if not session.expect_from(start, f"svc: {unit} accepted".encode(), timeout_s=30):
        test.fail(
            f"the supervisor did not accept {unit!r}.\n--- tail ---\n{session.tail()}\n"
        )
    if prompt and not session.expect_from(start, b"wamos> ", timeout_s=20):
        test.fail(f"no prompt after svc.\n--- tail ---\n{session.tail()}\n")


class SupervisorTests(unittest.TestCase):
    """The supervisor keeps submitted units running by their policy.

    The services sysinit.rc starts are units too, so the shell this test types
    into is itself supervised. The probe app (examples/c/sv_probe) is the unit
    under test: it crashes on demand, and a kenv key tells a restarted
    instance that it is one.
    """

    @classmethod
    def setUpClass(cls):
        cfg = default_config()
        cls.session = QemuSession(cfg, timeout_s=120, echo=True)
        cls.session.start()
        cls.session.require_prompt()

    @classmethod
    def tearDownClass(cls):
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def test_1_boot_services_came_up_without_a_failure(self):
        log = self.session.syslog_tail(1 << 20)
        # require_prompt already waited for the milestone; it is said once,
        # and it is the only thing the supervisor says on a clean boot.
        self.assertRegex(
            log, r"\[supervisor\] boot complete at \d+ ms: 8 required units up"
        )
        self.assertEqual(log.count("[supervisor] boot complete"), 1)
        # Kernel init spawns sysinit on fs-manager's word that /wasmos is
        # mounted, so the one spawn reads it: no failed read, no retry.
        #
        # Regression: 2026-11-19-fsmgr-mount-reply-pulls-pm -- with sysinit no
        # longer waiting for device-manager, its spawns overlap the mounts
        # device-manager still makes, and a read timed out after 15 s: on a
        # mount driver's spawn reply fs-manager asked the PM, synchronously,
        # for the backend class, while the PM was waiting for fs-manager to
        # answer its read of the next module. Each waited on the other until
        # the PM gave up, and gfx_smoke never started.
        self.assertEqual(log.count("[init] /wasmos is mounted; spawning sysinit"), 1)
        self.assertNotIn("[pm] spawn_path fs read failed", log)
        # Regression: #546 -- under x86_64 TCG the workbench and the file
        # chooser missed the supervisor's 10 s readiness deadline on every
        # boot and were killed and restarted: WARP compiled them at start,
        # with no AOT binary, inside that window.
        for line in log.splitlines():
            if line.startswith("[supervisor] boot complete"):
                continue
            self.assertFalse(
                line.startswith("[supervisor]"),
                f"the supervisor reported on a clean boot: {line!r}\n"
                f"--- syslog ---\n{log[-3000:]}\n",
            )
            self.assertFalse(
                line.startswith("[sysinit] service failed"),
                f"sysinit could not hand over a unit: {line!r}",
            )

    def test_2_a_crashed_unit_is_restarted(self):
        _submit(self, self.session, f"probe-once {PROBE} -- crash-once probe-once")
        log = _syslog_wait(self.session, "[sv-probe] probe-once up after a restart", 30)
        self.assertTrue(
            log,
            "the crashed probe did not come back.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn(
            "[supervisor] probe-once ended (trapped",
            log,
            "the restart was not caused by, or not logged as, the trap",
        )
        # Regression: #696 -- an entry that
        # trapped ended its process with status -1, which names no reason; the
        # status is the packed app_entry.TRAPPED (abi/errors.yaml: domain 43,
        # code 4).
        self.assertIn(
            f"[supervisor] probe-once ended (trapped, status {APP_ENTRY_TRAPPED})",
            log,
            "the trap's exit status is not app_entry.TRAPPED",
        )
        self.assertIn("; restart 1 in ", log, "the restart was not the first one")

    def test_3_a_unit_that_keeps_crashing_is_given_up(self):
        _submit(self, self.session, f"probe-loop {PROBE} -- crash probe-loop")
        needle = "[supervisor] probe-loop failed (trapped"
        log = _syslog_wait(self.session, needle, 60)
        self.assertTrue(
            log,
            "the crash-looping probe was never given up on.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn("after 4 restarts; giving up", log)
        # Given up means no further start: the count of crashes stays at the
        # five the limit allowed.
        time.sleep(3.0)
        log = self.session.syslog_tail(1 << 20)
        self.assertEqual(log.count(needle), 1, "the give-up was logged more than once")
        self.assertEqual(
            log.count("[sv-probe] probe-loop crashing before READY"),
            5,
            "the probe was started a different number of times than the limit allows",
        )

    @requires_package("system/services/logger.wap", "system/services/fontsvc.wap")
    def test_5_svc_list_reports_every_unit(self):
        rows = _list_rows(self, self.session)
        for unit in ("vt", "logger", "fontsvc", "gfxcomp", "cli@tty1"):
            self.assertIn(unit, rows, f"svc list is missing {unit}: {rows}")
            state, pid = rows[unit][0], rows[unit][1]
            self.assertIn(state, ("running", "stable"), f"{unit} is {state}")
            self.assertNotEqual(pid, "0", f"{unit} reports no pid")
        # test_3 gave this one up: no instance, the four restarts it got, and
        # the trap that ended it.
        self.assertIn("probe-loop", rows, f"svc list is missing probe-loop: {rows}")
        self.assertEqual(
            rows["probe-loop"][:3], ["failed", "0", "4"], rows["probe-loop"]
        )
        self.assertEqual(rows["probe-loop"][3], "trapped", rows["probe-loop"])

    @requires_package("system/drivers/virtio_rng.wap")
    def test_5a_svc_list_columns_line_up(self):
        # Regression: 2026-11-22-svc-list-fixed-columns -- the columns sat at
        # fixed offsets sized for a 19-character unit name, so a longer one
        # (virtio_rng@pci:00:04.0, 22) pushed its row's STATE, PID, RESTARTS
        # and LAST out from under their headings.
        out = _svc(self, self.session, "list")
        header, rows = _table_rows(out)
        starts = [header.index(h) for h in ("STATE", "PID", "RESTARTS", "LAST")]
        self.assertTrue(
            any(len(line.split()[0]) > 19 for line in rows),
            f"no unit name long enough to test the layout:\n{out}",
        )
        for line in rows:
            for start in starts:
                self.assertTrue(
                    start < len(line) and line[start - 1] == " " and line[start] != " ",
                    f"a column is not under its heading at {start}:\n{header}\n{line}",
                )

    def test_5b_the_boot_chain_is_supervised(self):
        # fs-manager, fs-tmpfs, fs-init and device-manager are the
        # supervisor's own units, spawned from their boot modules before
        # any filesystem exists, and critical: nothing stands in for them.
        for unit in ("fs-manager", "fs-tmpfs", "fs-init", "device-manager"):
            out = _svc(self, self.session, f"status {unit}")
            self.assertRegex(out, rf"{unit}: (running|stable), pid [1-9][0-9]*", out)
            self.assertIn("class=critical", out)
            self.assertIn("restarts: 0", out)

    def test_6_svc_status_reports_one_unit(self):
        out = _svc(self, self.session, "status cli@tty1")
        self.assertRegex(out, r"cli@tty1: (running|stable), pid [1-9][0-9]*")
        self.assertIn("restart=always class=required tty=1", out)
        # cli's READY names no loop endpoint, so it is not probed.
        self.assertIn("liveness: not probed", out)
        out = _svc(self, self.session, "status no-such-unit")
        self.assertIn("svc: no unit named no-such-unit", out)

    def test_7_a_hung_unit_is_killed_and_restarted(self):
        # A hang never ends the process, so no exit tells the supervisor;
        # only the unanswered probes do.
        #
        # Regression: 2026-11-19-pm-kill-judged-by-the-pm -- the supervisor
        # logged the kill and the unit never ended: the PM checked that the
        # sender of PROC_IPC_KILL was the parent, then called process_kill,
        # which checked the PM's own pid instead, and the PM is nobody's
        # parent. Every supervisor kill (missed READY, missed probes) was a
        # no-op.
        _submit(
            self, self.session, f"probe-hang {PROBE} probe=1 -- hang-once probe-hang"
        )
        up = "[sv-probe] probe-hang up after a restart"
        log = _syslog_wait(self.session, up, 60)
        self.assertTrue(
            log,
            "the hung probe was not killed and restarted.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        steps = [
            "[sv-probe] probe-hang hanging in a nested receive",
            "[supervisor] probe-hang missed 3 liveness probes; killing pid",
            "[supervisor] probe-hang ended (killed",
            up,
        ]
        at = [log.find(step) for step in steps]
        self.assertNotIn(-1, at, f"a step is missing: {dict(zip(steps, at))}")
        self.assertEqual(
            at, sorted(at), f"the steps are out of order: {dict(zip(steps, at))}"
        )
        out = _svc(self, self.session, "status probe-hang")
        self.assertRegex(out, r"probe-hang: (running|stable), pid [1-9][0-9]*")
        self.assertIn("restarts: 1", out)
        self.assertIn("last end: killed", out)
        self.assertIn("liveness: every 1000 ms", out)

    def test_8_a_busy_unit_that_returns_to_its_loop_is_not_killed(self):
        _submit(self, self.session, f"probe-busy {PROBE} probe=1 -- busy probe-busy")
        log = _syslog_wait(self.session, "[sv-probe] probe-busy done being busy", 60)
        self.assertTrue(
            log,
            "the busy probe never finished.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertNotIn(
            "[supervisor] probe-busy",
            log,
            "the supervisor acted on a unit that kept answering",
        )
        out = _svc(self, self.session, "status probe-busy")
        self.assertIn("restarts: 0", out)
        answered = re.search(
            r"liveness: every 1000 ms, (\d+) answered, 0 missed in a row", out
        )
        self.assertTrue(answered, f"svc status shows no clean probe record:\n{out}")
        self.assertGreaterEqual(
            int(answered.group(1)), 5, f"too few probes answered while busy:\n{out}"
        )

    def test_8a_a_child_follows_its_restarted_parent(self):
        """parent= binds a unit to its parent's instance: a new parent instance
        means a new child instance, and the child's restart budget is not spent
        on its parent's ends. Retracting the parent takes the child with it."""
        _submit(self, self.session, f"sv-par {PROBE} restart=always -- stay sv-par")
        _submit(self, self.session, f"sv-kid {PROBE} parent=sv-par -- stay sv-kid")
        for tag in ("sv-par", "sv-kid"):
            self.assertTrue(
                _syslog_wait(self.session, f"[sv-probe] {tag} up", 30),
                f"{tag} did not come up.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
            )
        out = _svc(self, self.session, "status sv-kid")
        self.assertIn("parent=sv-par", out)

        _svc(self, self.session, "kill sv-par")
        steps = [
            "[supervisor] sv-par ended (killed",
            "[supervisor] sv-kid stopping: its parent sv-par restarts; killing pid",
            "[supervisor] sv-kid ended for its parent (killed",
        ]
        log = _syslog_wait(self.session, steps[-1], 30)
        self.assertTrue(
            log,
            "the child was not stopped with its parent.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        at = [log.find(step) for step in steps]
        self.assertNotIn(-1, at, f"a step is missing: {dict(zip(steps, at))}")
        self.assertEqual(at, sorted(at), f"out of order: {dict(zip(steps, at))}")
        for tag in ("sv-par", "sv-kid"):
            self.assertTrue(
                _syslog_wait_count(self.session, f"[sv-probe] {tag} up", 2, 30),
                f"{tag} did not come back.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
            )
        rows = _list_rows(self, self.session)
        self.assertIn(rows["sv-kid"][0], ("starting", "running", "stable"))
        self.assertEqual(
            rows["sv-kid"][2], "1", f"the child's restarts: {rows['sv-kid']}"
        )
        self.assertNotIn("sv-kid failed", self.session.syslog_tail(1 << 20))

        out = _svc(self, self.session, "retract sv-par")
        self.assertRegex(out, r"svc: retracting sv-par \(pid [1-9][0-9]*\)")
        # The line after the instance's end, not the one announcing the kill.
        self.assertTrue(
            _syslog_wait(self.session, "[supervisor] sv-par retracted\n", 30)
            or _syslog_wait(self.session, "[supervisor] sv-par retracted\r\n", 1),
            f"the parent was not freed.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        # The two kills complete in either order on SMP, so the parent's line
        # says nothing about the child's: wait for the child's own completed
        # retraction, not the "retracted; killing" announcement, before reading
        # the table.
        self.assertTrue(
            _syslog_wait(self.session, "[supervisor] sv-kid retracted\n", 30)
            or _syslog_wait(self.session, "[supervisor] sv-kid retracted\r\n", 1),
            f"the child was not freed.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        log = self.session.syslog_tail(1 << 20)
        rows = _list_rows(self, self.session)
        self.assertNotIn("sv-par", rows)
        self.assertNotIn("sv-kid", rows)
        # Retraction is not a failure, so nothing was restarted for it.
        self.assertEqual(log.count("[sv-probe] sv-par up"), 2)

    def test_8b_a_child_of_a_parent_that_gave_up_is_degraded(self):
        _submit(self, self.session, f"sv-lone {PROBE} restart=never -- stay sv-lone")
        _submit(self, self.session, f"sv-dep {PROBE} parent=sv-lone -- stay sv-dep")
        self.assertTrue(
            _syslog_wait(self.session, "[sv-probe] sv-dep up", 30),
            f"sv-dep did not come up.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        _svc(self, self.session, "kill sv-lone")
        log = _syslog_wait(
            self.session, "[supervisor] sv-dep degraded: its parent sv-lone is down", 30
        )
        self.assertTrue(
            log,
            "the child of a parent that gave up was not degraded.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn("[supervisor] sv-lone failed (killed", log)
        rows = _list_rows(self, self.session)
        self.assertEqual(rows["sv-lone"][0], "failed")
        self.assertEqual(rows["sv-dep"][0], "degraded")
        self.assertEqual(
            log.count("[sv-probe] sv-dep up"), 1, "a degraded child is not respawned"
        )

        # A unit submitted under a parent that is down is held, not spawned.
        _submit(self, self.session, f"sv-late {PROBE} parent=sv-lone -- stay sv-late")
        self.assertEqual(_list_rows(self, self.session)["sv-late"][0], "degraded")
        out = _svc(
            self, self.session, f"submit sv-orphan {PROBE} parent=nobody -- stay x"
        )
        self.assertIn("svc: no parent unit of that name", out)

        out = _svc(self, self.session, "retract sv-lone")
        self.assertIn("svc: sv-lone retracted", out)
        rows = _list_rows(self, self.session)
        for unit in ("sv-lone", "sv-dep", "sv-late"):
            self.assertNotIn(unit, rows)
        self.assertNotIn("[sv-probe] sv-late up", self.session.syslog_tail(1 << 20))

        out = _svc(self, self.session, "retract fs-manager")
        self.assertIn("svc: the unit or one bound to it is critical", out)
        self.assertIn("fs-manager", _list_rows(self, self.session))

    def test_8c_a_stopped_unit_stays_down_until_it_is_started(self):
        # A stop is the operator's, not a failure: an always unit is not
        # restarted and nothing is counted, its children are held degraded,
        # and a start brings back the unit and its children together.
        _submit(self, self.session, f"sv-sp {PROBE} restart=always -- stay sv-sp")
        _submit(self, self.session, f"sv-sc {PROBE} parent=sv-sp -- stay sv-sc")
        for tag in ("sv-sp", "sv-sc"):
            self.assertTrue(
                _syslog_wait(self.session, f"[sv-probe] {tag} up", 30),
                f"{tag} did not come up.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
            )
        out = _svc(self, self.session, "stop sv-sp")
        self.assertRegex(out, r"svc: stopping sv-sp \(pid [1-9][0-9]*\)")
        for line in (
            "[supervisor] sv-sp stopped (killed",
            "[supervisor] sv-sc degraded: its parent sv-sp is down",
        ):
            self.assertTrue(
                _syslog_wait(self.session, line, 30),
                f"missing {line!r}.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
            )
        rows = _list_rows(self, self.session)
        self.assertEqual(rows["sv-sp"][0], "stopped")
        self.assertEqual(rows["sv-sp"][2], "0", "a stop is not a restart")
        self.assertEqual(rows["sv-sc"][0], "degraded")
        log = self.session.syslog_tail(1 << 20)
        self.assertNotIn("[supervisor] sv-sp ended", log)
        self.assertEqual(
            log.count("[sv-probe] sv-sp up"), 1, "a stopped unit is not restarted"
        )

        out = _svc(self, self.session, "stop sv-sp")
        self.assertIn("svc: the unit has no running instance", out)
        out = _svc(self, self.session, "start sv-sc")
        self.assertIn("svc: the unit's parent is down; start the parent", out)
        out = _svc(self, self.session, "start sv-sp")
        self.assertIn("svc: starting sv-sp", out)
        for tag in ("sv-sp", "sv-sc"):
            self.assertTrue(
                _syslog_wait_count(self.session, f"[sv-probe] {tag} up", 2, 30),
                f"{tag} did not come back.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
            )
        rows = _list_rows(self, self.session)
        self.assertIn(rows["sv-sp"][0], ("starting", "running", "stable"))
        self.assertIn(rows["sv-sc"][0], ("starting", "running", "stable"))
        self.assertEqual(rows["sv-sp"][2], "0", "a start is not a restart")
        out = _svc(self, self.session, "start sv-sp")
        self.assertIn("svc: the unit is not stopped, failed or degraded", out)

        # A stopped unit is removed with retract, its degraded child with it.
        out = _svc(self, self.session, "stop sv-sp")
        self.assertRegex(out, r"svc: stopping sv-sp \(pid [1-9][0-9]*\)")
        self.assertTrue(
            _syslog_wait_count(
                self.session, "[supervisor] sv-sp stopped (killed", 2, 30
            ),
            f"sv-sp did not stop.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertTrue(
            _syslog_wait_count(
                self.session,
                "[supervisor] sv-sc degraded: its parent sv-sp is down",
                2,
                30,
            ),
            f"sv-sc was not degraded.\n--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        out = _svc(self, self.session, "retract sv-sp")
        self.assertIn("svc: sv-sp retracted", out)
        rows = _list_rows(self, self.session)
        self.assertNotIn("sv-sp", rows)
        self.assertNotIn("sv-sc", rows)

        out = _svc(self, self.session, "stop fs-manager")
        self.assertIn("svc: the unit or one bound to it is critical", out)
        self.assertIn(
            _list_rows(self, self.session)["fs-manager"][0], ("running", "stable")
        )

    def test_8d_a_unit_that_gave_up_can_be_started_again(self):
        # test_3 left probe-loop failed after five crashes. A start clears its
        # intensity window, so it gets five more ends before it gives up again.
        self.assertEqual(_list_rows(self, self.session)["probe-loop"][0], "failed")
        out = _svc(self, self.session, "start probe-loop")
        self.assertIn("svc: starting probe-loop", out)
        needle = "[supervisor] probe-loop failed (trapped"
        log = _syslog_wait_count(self.session, needle, 2, 60)
        self.assertTrue(
            log,
            "the started probe was never given up on again.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn("after 8 restarts; giving up", log)
        self.assertEqual(
            log.count("[sv-probe] probe-loop crashing before READY"),
            10,
            "the start did not give the unit a fresh window of five ends",
        )

    @unittest.skipIf(
        build_config_enabled("WASMOS_RTC_EFI"),
        "the firmware clock (WASMOS_RTC_EFI) starts from a boot rule, which is not "
        "a supervised unit",
    )
    def test_9_a_killed_driver_is_restarted_and_serves_again(self):
        # device-manager hands the clock driver to the supervisor (default.rules,
        # ENV{RESTART}="on-failure"), so a kill on request is a failure the
        # supervisor restarts it from, and date reaches the new instance. The
        # unit is the CMOS rtc on x86_64 and the PL031 on aarch64 (the default
        # WASMOS_RTC_PL031; the firmware clock is a boot rule, not supervised).
        unit = RTC_UNIT[guest_arch()]
        before = _list_rows(self, self.session)
        self.assertIn(unit, before, f"rtc is not a supervised unit: {sorted(before)}")
        self.assertIn(before[unit][0], ("running", "stable"))
        old_pid = before[unit][1]
        restarts = int(before[unit][2])

        out = _svc(self, self.session, f"kill {unit}")
        self.assertIn(f"svc: killing {unit} (pid {old_pid})", out)
        requested = f"[supervisor] {unit} kill requested; killing pid {old_pid}"
        ended = f"[supervisor] {unit} ended (killed"
        log = _syslog_wait(self.session, ended, 30)
        self.assertTrue(
            log,
            f"{unit} did not end.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn(requested, log)
        self.assertLess(log.find(requested), log.find(ended))
        # Regression: 2026-11-20-acpi-caps-inherit-pci-function -- device-manager
        # built an ACPI rule's grants on top of the previous PCI rule's without
        # clearing them, so rtc was spawned naming virtio-rng's PCI function,
        # and killing rtc made the kernel quiesce virtio-rng's device: bus
        # mastering and MSI-X off under a live driver, whose entropy requests
        # then timed out.
        self.assertNotRegex(
            log,
            rf"MSI off for pid {old_pid}\b",
            "rtc's end quiesced a PCI function: its grants named one it does not drive",
        )
        # The kill is a failure, so the on-failure unit is restarted.
        self.assertRegex(
            log,
            re.escape(ended) + rf", status -?\d+\); restart {restarts + 1} in ",
        )

        deadline = time.time() + 30
        row = []
        while time.time() < deadline:
            row = _list_rows(self, self.session).get(unit, [])
            if row and row[0] in ("running", "stable") and row[1] != old_pid:
                break
            time.sleep(0.5)
        self.assertTrue(
            row and row[0] in ("running", "stable") and row[1] != old_pid,
            f"{unit} did not come back as a new instance: {row}",
        )
        self.assertEqual(int(row[2]), restarts + 1)

        out = _svc(self, self.session, "status " + unit)
        self.assertIn("last end: killed", out)
        start = self.session.send_command("date", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=30),
            f"no prompt after date.\n--- tail ---\n{self.session.tail()}\n",
        )
        out = self.session.buf[start:].decode("utf-8", errors="replace")
        self.assertRegex(
            out,
            r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}",
            f"date did not reach the restarted rtc:\n{out}",
        )

        out = _svc(self, self.session, "kill no-such-unit")
        self.assertIn("svc: no unit of that name", out)

    def _entropy(self, tag: str) -> None:
        """sv_probe asks the hrng provider for bytes its device DMAs in. Run
        from the shell it has a tty, so its line is on the console, not in the
        kernel log."""
        start = self.session.send_command(f"sv_probe entropy {tag}", timeout_s=20)
        # The whole line, up to its end: the console delivers it in pieces, and
        # a check on a partial line reads "entropy o" as a failure.
        line = re.compile(
            rb"\[sv-probe\] " + re.escape(tag.encode()) + rb" entropy [^\r\n]*\r?\n"
        )
        self.assertTrue(
            self.session.expect_from(start, line, timeout_s=30),
            f"sv_probe did not report.\n--- tail ---\n{self.session.tail()}\n",
        )
        out = self.session.buf[start:].decode("utf-8", errors="replace")
        self.assertIn(
            f"[sv-probe] {tag} entropy ok", out, f"no entropy from virtio-rng:\n{out}"
        )

    @requires_package("system/drivers/virtio_rng.wap")
    def test_9a_a_killed_dma_driver_is_quiesced_and_restarted(self):
        # virtio-rng drives DMA. Its rule hands it to the supervisor with its
        # PCI function in the grants, so the kernel quiesces the function at
        # its end -- bus mastering and MSI off before the reap recycles the
        # frames the device writes -- and the restarted instance serves DMA'd
        # entropy again.
        before = _list_rows(self, self.session)
        units = [u for u in before if u.startswith("virtio_rng@pci:")]
        self.assertEqual(
            len(units), 1, f"virtio-rng is not a supervised unit: {sorted(before)}"
        )
        unit = units[0]
        self.assertIn(before[unit][0], ("running", "stable"))
        old_pid = before[unit][1]
        restarts = int(before[unit][2])
        self._entropy("rng-before")

        _svc(self, self.session, f"kill {unit}")
        function = unit.split("@pci:", 1)[1]
        quiesced = (
            f"[pci] quiesced {function}: bus mastering and MSI off for pid {old_pid}"
        )
        log = _syslog_wait(self.session, quiesced, 30)
        self.assertTrue(
            log,
            f"{unit}'s function was not quiesced.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )

        deadline = time.time() + 30
        row = []
        while time.time() < deadline:
            row = _list_rows(self, self.session).get(unit, [])
            if row and row[0] in ("running", "stable") and row[1] != old_pid:
                break
            time.sleep(0.5)
        self.assertTrue(
            row and row[0] in ("running", "stable") and row[1] != old_pid,
            f"{unit} did not come back as a new instance: {row}",
        )
        self.assertEqual(int(row[2]), restarts + 1)
        log = self.session.syslog_tail(1 << 20)
        self.assertGreater(
            log.rfind("[virtio-rng] msix enabled"),
            log.find(quiesced),
            "the new instance did not bind its MSI-X vector after the quiesce",
        )
        self._entropy("rng-after")

    def test_9b_a_killed_vt_brings_the_shell_back(self):
        # Runs last in this session: the vt carries the console the harness
        # types into, so everything after it runs against the restarted pair.
        #
        # Regression: 2026-11-19-cli-keeps-a-dead-vt -- the shell awaited "vt"
        # once and kept its endpoint, so after the supervisor restarted the vt
        # the console shell wrote to and read from an endpoint nobody served:
        # no prompt, no input, until reboot.
        # The vt carries svc's own output, so its answer and the old shell's
        # next prompt may never reach the console; the kernel log tells.
        # Every prompt after the command's echo is the restarted shell's.
        mark = self.session.send_command("svc kill vt", timeout_s=20)
        steps = [
            "[supervisor] vt kill requested; killing pid",
            "[supervisor] vt ended (killed",
            "[supervisor] cli@tty1 ended",
        ]
        log = _syslog_wait(self.session, steps[-1], 30)
        self.assertTrue(
            log,
            "the console shell did not end with its vt.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        at = [log.find(step) for step in steps]
        self.assertNotIn(-1, at, f"a step is missing: {dict(zip(steps, at))}")
        self.assertEqual(at, sorted(at), f"out of order: {dict(zip(steps, at))}")

        # The restarted shell answers through the restarted vt.
        self.assertTrue(
            self.session.expect_from(mark, b"wamos> ", timeout_s=60),
            f"no prompt after the vt restart.\n--- tail ---\n{self.session.tail()}\n",
        )
        start = self.session.send_command("echo vt-came-back", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"vt-came-back", timeout_s=30),
            f"the restarted shell did not answer.\n--- tail ---\n{self.session.tail()}\n",
        )
        out = _svc(self, self.session, "status vt")
        self.assertRegex(out, r"vt: (running|stable), pid [1-9][0-9]*")
        self.assertIn("restarts: 1", out)

    def test_9c_a_driver_whose_device_left_ends_device_gone(self):
        # A process ending itself may record PROC_EXIT_REASON_DEVICE_GONE
        # through proc_exit_reason, and the supervisor reports that reason
        # (docs/architecture/43-device-lifecycle.md). restart=never keeps the
        # outcome independent of the restart policy, which #718 changes.
        _submit(
            self, self.session, f"probe-gone {PROBE} restart=never -- gone probe-gone"
        )
        log = _syslog_wait(self.session, "(device gone, status 7)", 30)
        self.assertTrue(
            log,
            "the probe's end was not reported as device gone.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertRegex(
            log, r"\[supervisor\] probe-gone [a-z ]+ \(device gone, status 7\)"
        )
        self.assertNotIn(
            "[sv-probe] probe-gone still running after proc_exit_reason",
            self.session.syslog_tail(1 << 20),
            "proc_exit_reason returned instead of ending the process",
        )
        rows = _list_rows(self, self.session)
        self.assertIn("probe-gone", rows)
        self.assertEqual(
            rows["probe-gone"][3:5], ["device", "gone"], rows["probe-gone"]
        )

    def test_9d_a_process_cannot_record_a_trap_for_itself(self):
        # TRAPPED is recorded only by the runtime that caught the trap; a
        # process asking for it is refused and goes on running.
        _submit(
            self,
            self.session,
            f"probe-bad {PROBE} restart=never -- bad-reason probe-bad",
        )
        log = _syslog_wait(self.session, "[sv-probe] probe-bad bad reason", 30)
        self.assertTrue(
            log,
            "the probe never reported what proc_exit_reason answered.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        self.assertIn("[sv-probe] probe-bad bad reason refused", log)

    def test_4_a_duplicate_unit_is_refused(self):
        start = self.session.send_command(
            f"svc submit probe-once {PROBE} -- crash probe-dup", timeout_s=20
        )
        self.assertTrue(
            self.session.expect_from(
                start, b"svc: a unit of that name exists", timeout_s=30
            ),
            f"a second unit of the same name was accepted.\n--- tail ---\n{self.session.tail()}\n",
        )
        self.session.expect_from(start, b"wamos> ", timeout_s=20)


def _await_new_instance(
    test, session, unit: str, old_pid: str, timeout_s: float = 30
) -> list:
    """The unit's `svc list` row once it runs as a different pid than old_pid."""
    deadline = time.time() + timeout_s
    row = []
    while time.time() < deadline:
        row = _list_rows(test, session).get(unit, [])
        if row and row[0] in ("running", "stable") and row[1] != old_pid:
            return row
        time.sleep(0.5)
    test.fail(f"{unit} did not come back as a new instance: {row}")
    return row


class SupervisorTableTests(unittest.TestCase):
    """The unit table has no fixed size. On a boot of its own: every process
    this test starts (one svc per submission) adds to what a session has
    spawned, and a session holds at most as many wasm processes at once as the
    kernel has linear-memory slots (#182), so stacked on SupervisorTests'
    spawns it would test that ceiling, not this table."""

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

    def test_the_table_holds_more_units_than_it_once_had_slots(self):
        # The unit table grows with the submissions. It once had 32 slots, and
        # a boot alone held 23 units, so a few more drivers or mounts were
        # refused NO_SPACE. Fill it to 50 with units that hold no process: the
        # children of a parent that gave up are held degraded and never
        # spawned, so the table's growth is measured apart from what the
        # kernel lets run at once. svc list -- which first asks for room for
        # 32 -- shows every one.
        target = 50
        parent = "sv-nparent"
        _submit(self, self.session, f"{parent} {PROBE} restart=never -- crash {parent}")
        self.assertTrue(
            _syslog_wait(self.session, f"[supervisor] {parent} failed", 60),
            f"{parent} was never given up on.\n"
            f"--- syslog ---\n{self.session.syslog_tail(4096)}\n",
        )
        held = _list_rows(self, self.session)
        names = [f"sv-n{i:02d}" for i in range(max(0, target - len(held)))]
        for name in names:
            _submit(
                self, self.session, f"{name} {PROBE} parent={parent} -- stay {name}"
            )
        out = _svc(self, self.session, "list")
        self.assertNotIn("listing incomplete", out, out)
        rows = _list_rows(self, self.session)
        self.assertGreaterEqual(len(rows), target, f"svc list showed {sorted(rows)}")
        for name in names:
            self.assertIn(name, rows, f"{name} is missing from svc list")
            self.assertEqual(rows[name][0], "degraded", f"{name}: {rows[name]}")
        # Retracting the parent retracts the tree; the slots are returned, and
        # the table takes a unit again.
        self.assertIn(
            f"svc: {parent} retracted", _svc(self, self.session, f"retract {parent}")
        )
        rows = _list_rows(self, self.session)
        for name in [parent, *names]:
            self.assertNotIn(name, rows, f"{name} was not retracted")
        _submit(self, self.session, f"{parent} {PROBE} restart=never -- crash again")
        self.assertIn(parent, _list_rows(self, self.session))
        self.assertTrue(
            _syslog_wait_count(self.session, f"[supervisor] {parent} failed", 2, 60)
        )
        self.assertIn(
            f"svc: {parent} retracted", _svc(self, self.session, f"retract {parent}")
        )


class SupervisorClientTests(unittest.TestCase):
    """A restart helps only if the provider's clients follow it. These restart a
    provider under its clients and check that each client either rebinds or
    ends so that its own supervisor restarts it."""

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

    def _cat_messages(self) -> str:
        start = self.session.send_command("cat /var/log/messages", timeout_s=20)
        self.assertTrue(
            self.session.expect_from(start, b"wamos> ", timeout_s=60),
            f"no prompt after cat.\n--- tail ---\n{self.session.tail()}\n",
        )
        return self.session.buf[start:].decode("utf-8", errors="replace")

    def _kill(self, unit: str) -> str:
        row = _list_rows(self, self.session).get(unit, [])
        self.assertTrue(
            row and row[0] in ("running", "stable"), f"{unit} is not up: {row}"
        )
        _svc(self, self.session, f"kill {unit}")
        return row[1]

    @requires_package("system/services/logger.wap")
    def test_1_a_restarted_logger_does_not_repeat_the_log(self):
        # Regression: 2026-11-20-logger-restart-duplicates -- a restarted
        # logger appended the kernel ring's whole retained backlog to
        # /var/log/messages again. It continues from the position the last
        # instance stored instead.
        line = "[supervisor] boot complete at"
        deadline = time.time() + 20
        while line not in self._cat_messages():
            self.assertLess(
                time.time(), deadline, "the logger never wrote the boot milestone"
            )
            time.sleep(1)
        old_pid = self._kill("logger")
        _await_new_instance(self, self.session, "logger", old_pid)
        ended = "[supervisor] logger ended (killed"
        deadline = time.time() + 20
        out = self._cat_messages()
        while ended not in out:
            self.assertLess(
                time.time(), deadline, "the new logger never wrote the restart"
            )
            time.sleep(1)
            out = self._cat_messages()
        self.assertEqual(
            out.count(line), 1, "the restarted logger wrote the backlog again"
        )

    @requires_package("system/services/workbench.wap")
    def test_2_workbench_follows_a_restarted_compositor(self):
        # workbench's window goes with the compositor. It ends with
        # WASMOS_PEER_GONE on the compositor's hangup and, restart=always,
        # comes back against the new one.
        bar = _list_rows(self, self.session).get("workbench", [])
        self.assertTrue(bar, "workbench is not a supervised unit")
        old_gfx = self._kill("gfxcomp")
        _await_new_instance(self, self.session, "gfxcomp", old_gfx)
        row = _await_new_instance(self, self.session, "workbench", bar[1])
        self.assertGreaterEqual(int(row[2]), 1)
        out = _svc(self, self.session, "status workbench")
        self.assertIn("last end: exited (status -8)", out)

    @requires_package("system/services/workbench.wap")
    def test_3_workbench_follows_a_restarted_font_service(self):
        # Text is rastered by the font service through an open font handle
        # that ends with it. workbench's next raster fails with
        # WASMOS_PEER_GONE (a call to a server that hung up no longer waits
        # forever) and it comes back against the new font service.
        bar = _list_rows(self, self.session).get("workbench", [])
        self.assertTrue(bar, "workbench is not a supervised unit")
        old_font = self._kill("fontsvc")
        _await_new_instance(self, self.session, "fontsvc", old_font)
        _await_new_instance(self, self.session, "workbench", bar[1])


@requires_arch(
    "x86_64", reason="x86_64 hardware: the kernel log on a second 16550 (COM2)"
)
class SupervisorCriticalTests(unittest.TestCase):
    """A critical unit is never restarted: its death halts the system, through
    the orderly shutdown sequence, with a line naming the unit and a dump of
    the unit table."""

    def test_a_critical_death_halts(self):
        cfg = default_config()
        # Read through the shutdown, which the virtio kernel-log port cannot
        # carry (its driver is shut down first): the kernel writes COM2 itself.
        cfg.klog_port = "com2"
        session = QemuSession(cfg, timeout_s=120, echo=True)
        session.start()
        try:
            session.require_prompt()
            _submit(
                self,
                session,
                f"probe-crit {PROBE} class=critical -- crash-once probe-crit",
                prompt=False,
            )
            self.assertTrue(
                _syslog_wait(
                    session, "[supervisor] critical unit probe-crit died (trapped", 30
                ),
                "the critical unit's death was not named.\n"
                f"--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
            log = _syslog_wait(session, "[pm] shutdown: begin", 30)
            self.assertTrue(
                log,
                "the orderly shutdown sequence did not run.\n"
                f"--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
            self.assertIn("; halting", log)
            self.assertIn("[supervisor] unit table:", log)
            self.assertIn(
                "[supervisor]   probe-crit failed pid=0 restarts=0 last=trapped", log
            )
            self.assertRegex(
                log, r"\[supervisor\]   cli@tty1 (running|stable) pid=[1-9]"
            )
            self.assertLess(
                log.index("[supervisor] unit table:"),
                log.index("[pm] shutdown: begin"),
                "the table must be dumped before the shutdown sequence",
            )
            self.assertTrue(
                session.wait_for_exit(60),
                f"the system did not power off.\n--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
            self.assertNotIn(
                "probe-crit up after a restart",
                session.syslog_tail(1 << 20),
                "a critical unit was restarted",
            )
        finally:
            session.force_stop()
            session.close()


@requires_arch(
    "x86_64", reason="x86_64 hardware: the kernel log on a second 16550 (COM2)"
)
class SupervisorBootChainDeathTests(unittest.TestCase):
    """A boot-chain unit's death is named and ends the system, like any
    critical unit's, instead of leaving it running without the service."""

    def test_device_managers_death_halts_naming_it(self):
        cfg = default_config()
        # Read through the shutdown, which the virtio kernel-log port cannot
        # carry (its driver is shut down first): the kernel writes COM2 itself.
        cfg.klog_port = "com2"
        session = QemuSession(cfg, timeout_s=120, echo=True)
        session.start()
        try:
            session.require_prompt()
            # Not _svc: the halt may come before the prompt does.
            session.send_command("svc kill device-manager", timeout_s=20)
            log = _syslog_wait(
                session, "[supervisor] critical unit device-manager died (killed", 30
            )
            self.assertTrue(
                log,
                "device-manager's death was not named.\n"
                f"--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
            self.assertIn("; halting", log)
            self.assertTrue(
                _syslog_wait(session, "[pm] shutdown: begin", 30),
                "the orderly shutdown sequence did not run.\n"
                f"--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
            self.assertTrue(
                session.wait_for_exit(60),
                f"the system did not power off.\n--- syslog ---\n{session.syslog_tail(4096)}\n",
            )
        finally:
            session.force_stop()
            session.close()


@requires_arch(
    "x86_64", reason="x86_64 hardware: the kernel log on a second 16550 (COM2)"
)
class SupervisorCriticalRebootTests(unittest.TestCase):
    """supervisor.on_critical=reboot: the same named line and dump, the orderly
    shutdown sequence, and then the machine reboots instead of powering off."""

    def test_a_critical_death_reboots(self):
        cfg = default_config()
        cfg.kernel_options = ("supervisor.on_critical=reboot",)
        # Read through the shutdown, which the virtio kernel-log port cannot
        # carry (its driver is shut down first): the kernel writes COM2 itself.
        cfg.klog_port = "com2"
        session = QemuSession(cfg, timeout_s=120, echo=True)
        session.start()
        try:
            session.require_prompt()
            _submit(
                self,
                session,
                f"probe-crit {PROBE} class=critical -- crash-once probe-crit",
                prompt=False,
            )
            # The firmware banner of the next boot is the reboot; the harness
            # reports it as GuestRestarted.
            with self.assertRaises(GuestRestarted):
                session.expect(b"never printed by any boot", timeout_s=90)
            log = session.syslog_tail(1 << 20)
            self.assertIn(
                "[supervisor] critical unit probe-crit died (trapped",
                log,
                f"the critical unit's death was not named.\n--- syslog ---\n{log[-4096:]}\n",
            )
            self.assertIn("; rebooting", log)
            self.assertIn("[supervisor] unit table:", log)
            self.assertIn(
                "[pm] shutdown: begin", log, "the reboot skipped the orderly shutdown"
            )
        finally:
            session.force_stop()
            session.close()


@requires_arch(
    "x86_64", reason="x86_64 hardware: the kernel log on a second 16550 (COM2)"
)
class SupervisorDeathPanicTests(unittest.TestCase):
    """The supervisor is a critical process: its own death is a kernel panic
    naming it. supervisor.fault=trap makes it trap on the first unit sysinit
    hands it."""

    def test_the_supervisors_death_panics(self):
        cfg = default_config()
        cfg.kernel_options = ("supervisor.fault=trap",)
        # The panic is read from the kernel log, which only COM2 carries: the
        # virtio kernel-log port needs a running driver.
        cfg.klog_port = "com2"
        # The only test in this file that MEANS to panic the guest.
        session = QemuSession(cfg, timeout_s=180, echo=False, panic_is_fatal=False)
        session.start()
        try:
            # No require_prompt: the boot dies at sysinit's first `service`.
            self.assertTrue(
                session.expect(b"END KERNEL PANIC", timeout_s=150),
                f"the supervisor's death did not panic.\n--- tail ---\n{session.tail()}\n",
            )
            self.assertIn(b"reason : critical_process_ended", session.buf)
            log = session.syslog_tail(1 << 20)
            self.assertIn("[supervisor] supervisor.fault=trap: trapping", log)
            self.assertRegex(
                log,
                r"\[kernel\] critical process supervisor \(pid \d+\) ended \(reason 2,",
                f"the panic does not name the supervisor.\n--- syslog ---\n{log[-4096:]}\n",
            )
        finally:
            session.force_stop()
            session.close()


if __name__ == "__main__":
    unittest.main()
