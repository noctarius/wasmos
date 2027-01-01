"""AOT code that requires ARMv8.1 LSE runs only on a system whose every CPU
has it; elsewhere the module is compiled at load, with LDAXR/STLXR loops.

examples/atomic_probe_lse.wap is atomic_probe with its aarch64 AOT binary
compiled for LSE (warp_aot --cpu-features lse): the .wap v17 record says the
code requires FEAT_LSE, and the package is signed like every example. The
kernel reads ID_AA64ISAR0_EL1 on every CPU (cpu_isa_features), masks the set
with WASMOS_WARP_ARM64_LSE, and hands the AOT binary to WARP only when the
record's features are in it (wasmos_app_aot_select); otherwise the JIT
compiles the module for the CPU it runs on
(docs/architecture/06-memory-management.md, "WASM Atomics";
docs/architecture/13-runtime-and-packaging.md, "AOT Binaries").

Two boots:
  - a Cortex-A72 (ARMv8.0, the Raspberry Pi 4's core) under TCG, which has
    no LSE: the kernel reports no LSE, falls back to the JIT for the LSE
    package and still runs every operation and the two-process contention
    run correctly, while the baseline package keeps its AOT code;
  - the default CPU: with LSE on every CPU and the switch on, the LSE AOT
    binary runs; with the switch off (or an LSE-less host CPU), the module is
    compiled at load, as on the A72.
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

from qemu_test_framework import (  # noqa: E402
    QemuSession,
    build_config_enabled,
    default_config,
    requires_arch,
)

# The kernel log lines (src/kernel/arch/aarch64/cpu_aarch64.c,
# src/kernel/warp_driver.cpp). The module's name ends a warp-driver line.
_ISA_LSE = "[cpu] ISA features of every CPU: lse\n"
_ISA_NONE = "[cpu] ISA features of every CPU: none\n"
_ATOMICS_LSE = "[warp-driver] atomics: LSE\n"
_ATOMICS_NO_CPU = (
    "[warp-driver] atomics: LDAXR/STLXR loops (not every CPU implements LSE)\n"
)
_ATOMICS_SWITCH_OFF = (
    "[warp-driver] atomics: LDAXR/STLXR loops (WASMOS_WARP_ARM64_LSE is off)\n"
)
_LSE_FALLBACK = (
    "[warp-driver] AOT binary requires a CPU feature this system does not offer, "
    "compiling atomic-probe-lse at load\n"
)
_LSE_AOT_USED = "[warp-driver] using AOT binary for atomic-probe-lse\n"
_BASELINE_AOT_USED = "[warp-driver] using AOT binary for atomic-probe\n"
_BASELINE_FALLBACK = (
    "[warp-driver] AOT binary requires a CPU feature this system does not offer, "
    "compiling atomic-probe at load\n"
)

_PEER_EP = re.compile(rb"\[atomic-rmw\] peer ep=(\d+)\r?\n")
_CONTENTION_OK = re.compile(
    rb"\[atomic-rmw\] contention ok rounds=(\d+) retries=(\d+) interleaved=(\d+)/(\d+)"
)


def _boot(cfg) -> QemuSession:
    session = QemuSession(cfg, timeout_s=600, echo=True)
    session.start()
    session.require_prompt(timeout_s=600)
    if not session.settle():
        tail = session.tail()
        session.close()
        raise RuntimeError(f"system never went idle after boot\n--- tail ---\n{tail}\n")
    return session


class _ProbeMixin:
    session = None

    @classmethod
    def tearDownClass(cls) -> None:
        if cls.session:
            cls.session.send("halt")
            cls.session.close()

    def _log(self, needle: str, timeout_s: float = 30) -> bool:
        return bool(self.session.syslog_wait_count(needle, 1, timeout_s=timeout_s))

    def _run_probe(self, path: str) -> None:
        mark = self.session.send_command(f"spawn {path}", timeout_s=60)
        self.assertTrue(
            self.session.expect_from(mark, b"[atomic-rmw] ok", timeout_s=240),
            f"{path} did not complete\n--- tail ---\n{self.session.tail()}",
        )
        self.assertNotIn(b"[atomic-rmw] FAILED", bytes(self.session.buf[mark:]))

    def _run_contention(self, path: str) -> None:
        mark = self.session.mark()
        self.session.send(f"spawn {path} peer")
        if not self.session.expect_from(mark, _PEER_EP, timeout_s=120):
            self.fail(
                f"the peer never printed its endpoint\n--- tail ---\n{self.session.tail()}"
            )
        ep = _PEER_EP.search(self.session.buf[mark:]).group(1).decode()
        self.session.send(f"spawn {path} owner {ep}")
        self.assertTrue(
            self.session.expect_from(mark, _CONTENTION_OK, timeout_s=600),
            f"the contention run did not complete\n--- tail ---\n{self.session.tail()}",
        )
        self.assertNotIn(b"[atomic-rmw] FAILED", bytes(self.session.buf[mark:]))


@requires_arch("aarch64", reason="LSE is an aarch64 extension")
class WarpLseAotWithoutLseTest(_ProbeMixin, unittest.TestCase):
    """A Cortex-A72, ARMv8.0: no CPU of the system implements LSE."""

    @classmethod
    def setUpClass(cls) -> None:
        cfg = default_config()
        cfg.cpu_model = "cortex-a72"
        cls.session = _boot(cfg)

    def test_a_the_kernel_finds_no_lse(self) -> None:
        self._run_probe("/examples/probes/atomic_probe")
        self.assertTrue(
            self._log(_ISA_NONE),
            f"the kernel did not report a system without LSE\n--- kernel log ---\n"
            f"{self.session.syslog_tail()}",
        )
        want = (
            _ATOMICS_NO_CPU
            if build_config_enabled("WASMOS_WARP_ARM64_LSE")
            else _ATOMICS_SWITCH_OFF
        )
        self.assertTrue(self._log(want), f"no {want!r}\n{self.session.syslog_tail()}")

    def test_b_an_lse_aot_binary_falls_back_to_the_jit(self) -> None:
        self._run_probe("/examples/probes/atomic_probe_lse")
        if build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            self.assertTrue(
                self._log(_LSE_FALLBACK),
                f"the LSE AOT binary was not refused\n--- kernel log ---\n"
                f"{self.session.syslog_tail()}",
            )
            self.assertNotIn(_LSE_AOT_USED, self.session.syslog_tail(1 << 22))
            # atomic_probe's aarch64 binary is the tree's AOT target: the
            # baseline, which runs on the same CPU, or LSE under
            # WASMOS_WARP_AOT_ARM64_LSE, which falls back like atomic_probe_lse.
            if build_config_enabled("WASMOS_WARP_AOT_ARM64_LSE"):
                want = _BASELINE_FALLBACK
            else:
                want = _BASELINE_AOT_USED
            self.assertTrue(
                self._log(want), f"no {want!r}\n{self.session.syslog_tail()}"
            )

    def test_c_the_jit_fallback_loses_no_update(self) -> None:
        self._run_contention("/examples/probes/atomic_probe_lse")


@requires_arch("aarch64", reason="LSE is an aarch64 extension")
class WarpLseAotDefaultCpuTest(_ProbeMixin, unittest.TestCase):
    """The default CPU (the host's under HVF or KVM, "max" under TCG): the LSE
    AOT binary runs exactly when every CPU has LSE and the switch permits it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.session = _boot(default_config())

    def test_the_lse_aot_binary_runs_where_lse_is_offered(self) -> None:
        self._run_probe("/examples/probes/atomic_probe_lse")
        log = self.session.syslog_tail(1 << 22)
        self.assertTrue(
            _ISA_LSE in log or _ISA_NONE in log,
            f"the kernel did not report its ISA features\n--- kernel log ---\n{log}",
        )
        permitted = build_config_enabled("WASMOS_WARP_ARM64_LSE")
        offered = _ISA_LSE in log and permitted
        print(f"LSE offered to WARP: {offered}")
        if offered:
            reason = _ATOMICS_LSE
        elif not permitted:
            reason = _ATOMICS_SWITCH_OFF
        else:
            reason = _ATOMICS_NO_CPU
        self.assertIn(reason, log)
        if build_config_enabled("WASMOS_WARP_RUNTIME_LOAD_AOT"):
            self.assertIn(_LSE_AOT_USED if offered else _LSE_FALLBACK, log)
            self.assertNotIn(_LSE_FALLBACK if offered else _LSE_AOT_USED, log)

    def test_the_lse_package_loses_no_update(self) -> None:
        self._run_contention("/examples/probes/atomic_probe_lse")


if __name__ == "__main__":
    unittest.main()
