#!/usr/bin/env python3
"""Boot QEMU and assert the ring3 smoke markers appear before halt.

The markers exist only in a kernel configured with the `WASMOS_RING3_SMOKE`
Kconfig option, which compiles in the probe processes. This script does not set
it: `run-qemu-ring3-test` configures a separate tree with
`--set WASMOS_RING3_SMOKE=y` (`scripts/system/BUILD.py`) and runs this script
against that tree's ESP. Run that target.

Reading a failure:

- Every marker missing — the ESP came from a tree without the option, so the
  probes were never compiled.
- One or two missing — the probes ran; the failure is real.
- A vector-match marker missing while its `exit status` sibling fires — the
  probe ran and faulted, and the expected exception vector is what is wrong.
  Some vectors are emulator-dependent under TCG; see the ring3-fault-db note in
  arch/x86_64/cpu_x86_64.c.
"""

import argparse

from qemu_test_framework import (
    QemuConfig,
    QemuSession,
    default_config,
    default_userfs_image,
)


def main():
    parser = argparse.ArgumentParser(
        description="Run QEMU and assert ring3 smoke markers before halt."
    )
    parser.add_argument("--ovmf-code", default="")
    parser.add_argument("--ovmf-vars", default="")
    parser.add_argument("--esp", default="")
    parser.add_argument("--userfs-image", dest="userfs_image", default="")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--require-threading", action="store_true")
    args = parser.parse_args()

    if args.ovmf_code or args.esp:
        userfs = default_userfs_image(args.esp, args.userfs_image)
        cfg = QemuConfig(args.ovmf_code, args.ovmf_vars, args.esp, userfs)
    else:
        cfg = default_config()
    # A kernel self-test tree: on x86_64 the kernel log goes to COM2, which the
    # kernel writes itself, rather than to the virtio console a user-space
    # driver feeds -- the self-tests run before (or without) that driver, and
    # their failures are what the log must show. aarch64 has no second UART, so
    # its log stays on the virtio console, whose driver replays the kernel log
    # from its first line.
    if cfg.arch == "x86_64":
        cfg.klog_port = "com2"

    # Markers both architectures emit: the native and threading probes, the IPC
    # smoke process (its A64 counterpart drives the same syscalls on aarch64),
    # the process-manager owner checks, and the preemption stress.
    required = [
        b"[kernel] kmain",
        b"native-call-smoke: ipc-call ok",
        b"[test] ring3 native abi ok",
        b"[test] ring3 native gettid ok",
        b"[test] ring3 native api syscalls ok",
        b"[test] ring3 thread exit syscall ok",
        b"[test] ring3 thread create syscall ok",
        b"[test] ring3 thread join syscall ok",
        b"[test] ring3 thread join self deny ok",
        b"[test] ring3 thread detach syscall ok",
        b"[test] ring3 thread detach invalid deny ok",
        b"[test] ring3 ipc syscall deny ok",
        b"[test] ring3 ipc syscall arg width deny ok",
        b"[test] ring3 ipc syscall control deny ok",
        b"[test] ring3 ipc syscall ok",
        b"[test] ring3 ipc call deny ok",
        b"[test] ring3 ipc call err rdx zero ok",
        b"[test] ring3 ipc call perm deny ok",
        b"[test] ring3 ipc call control deny ok",
        b"[test] ring3 ipc call ok",
        b"[test] ring3 ipc call correlate ok",
        b"[test] ring3 ipc call source auth ok",
        b"[test] pm wait reply owner deny ok",
        b"[test] pm kill owner deny ok",
        b"[test] pm status owner deny ok",
        b"[test] pm spawn owner deny ok",
        b"[test] ring3 yield syscall ok",
        b"[test] ring3 thread yield syscall ok",
        b"[test] ring3 syscall ok",
        b"[test] ring3 preempt stress ok",
    ]
    # The fault probes, which differ by architecture. x86_64 runs twelve, one
    # per exception class; aarch64 runs the seven it has a counterpart for,
    # under the same names (kernel_ring3_suite_runtime.c), and no #DE, #DB,
    # #OF, #NM or #SS probe.
    if cfg.arch == "aarch64":
        required += [
            b"[test] ring3 fault isolate ok",
            b"[test] ring3 fault write reason ok",
            b"[test] ring3 fault exec reason ok",
            b"[test] ring3 fault ud reason ok",
            b"[test] ring3 fault gp reason ok",
            b"[test] ring3 fault bp reason ok",
            b"[test] ring3 fault ac reason ok",
            b"[test] ring3 fault exit status ok",
            b"[test] ring3 fault write exit status ok",
            b"[test] ring3 fault exec exit status ok",
            b"[test] ring3 fault ud exit status ok",
            b"[test] ring3 fault gp exit status ok",
            b"[test] ring3 fault bp exit status ok",
            b"[test] ring3 fault ac exit status ok",
        ]
    else:
        required += [
            b"[fault] user-pf pid=",
            b"reason=user_to_kernel",
            b"reason=write_violation",
            b"reason=exec_violation",
            b"[test] ring3 fault isolate ok",
            b"[test] ring3 fault write reason ok",
            b"[test] ring3 fault exec reason ok",
            b"[test] ring3 fault ud reason ok",
            b"[test] ring3 fault gp reason ok",
            b"[test] ring3 fault de reason ok",
            b"[test] ring3 fault db reason ok",
            b"[test] ring3 fault of reason ok",
            b"[test] ring3 fault nm reason ok",
            b"[test] ring3 fault ss reason ok",
            b"[test] ring3 fault ac reason ok",
            b"[test] ring3 fault exit status ok",
            b"[test] ring3 fault write exit status ok",
            b"[test] ring3 fault exec exit status ok",
            b"[test] ring3 fault ud exit status ok",
            b"[test] ring3 fault gp exit status ok",
            b"[test] ring3 fault de exit status ok",
            b"[test] ring3 fault db exit status ok",
            b"[test] ring3 fault of exit status ok",
            b"[test] ring3 fault nm exit status ok",
            b"[test] ring3 fault ss exit status ok",
            b"[test] ring3 fault ac exit status ok",
        ]
    if args.require_threading:
        required.extend(
            [
                b"[kernel] ring3 threading pid=",
                b"[test] ring3 thread create syscall ok",
                b"[test] ring3 thread join syscall ok",
                b"[test] ring3 thread join self deny ok",
                b"[test] ring3 thread detach syscall ok",
                b"[test] ring3 thread detach invalid deny ok",
                b"[test] ring3 thread detach join deny ok",
                b"[test] ring3 thread start record ok",
                b"[test] threading wait kill wake ok",
            ]
        )

    with QemuSession(cfg, timeout_s=args.timeout) as session:
        for needle in required:
            if not session.expect(needle):
                return 1
        if not session.expect(b"wamos> "):
            return 1
        failure = session.halt()
        if failure:
            print(f"FAIL: {failure}", flush=True)
            print(session.tail(), flush=True)
            return 1
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
