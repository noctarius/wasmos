#!/usr/bin/env python3
import argparse
import sys

from qemu_test_framework import (
    switched_off_packages,
    QemuConfig,
    QemuSession,
    default_config,
    default_userfs_image,
)


def main():
    parser = argparse.ArgumentParser(description="Run QEMU and halt via CLI.")
    parser.add_argument("--ovmf-code", default="")
    parser.add_argument("--ovmf-vars", default="")
    parser.add_argument("--esp", default="")
    parser.add_argument("--userfs-image", dest="userfs_image", default="")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--smp", type=int, default=1)
    args = parser.parse_args()

    if args.ovmf_code or args.esp:
        userfs = default_userfs_image(args.esp, args.userfs_image)
        cfg = QemuConfig(
            args.ovmf_code, args.ovmf_vars, args.esp, userfs, smp_count=args.smp
        )
    else:
        cfg = default_config()

    with QemuSession(cfg, timeout_s=args.timeout) as session:
        # Fast fail: the kernel prints "[kernel] boot_info version=" immediately
        # after it accepts boot_info at kmain. If that early line does not appear
        # within a few seconds the boot is dead (e.g. it halted on
        # "[kernel] invalid boot_info"); don't wait out the whole timeout.
        if not session.expect(b"[kernel] boot_info version=", timeout_s=20):
            sys.stderr.write(
                "FAIL: kernel did not reach early boot within 20s (boot is dead)\n"
            )
            sys.stderr.write(session.tail() + "\n")
            return 1
        # Calculator is spawned by sysinit.rc before the CLI starts.
        # Wait for full initialisation (window created, first render done),
        # not just the early start log — catching that alone would miss
        # crashes that happen during ui_init or the first drain(). A tree
        # configured without the demo apps installs no calculator.
        if "apps/calculator.wap" not in switched_off_packages() and not session.expect(
            b"[calculator] ready"
        ):
            sys.stderr.write("FAIL: calculator did not fully initialise\n")
            sys.stderr.write(session.tail() + "\n")
            return 1
        # net-stack is the native async-service consumer. Its root coroutine
        # must be able to call the native kernel API before the generic boot
        # smoke can pass; the CLI alone does not prove that boundary.
        if not session.expect(b"[net-stack] lwip_init ok"):
            sys.stderr.write("FAIL: net-stack native async startup did not complete\n")
            sys.stderr.write(session.tail() + "\n")
            return 1
        if not session.expect(b"[net-stack] registered net.stack"):
            sys.stderr.write("FAIL: net-stack did not register after async startup\n")
            sys.stderr.write(session.tail() + "\n")
            return 1
        # Wait for CLI
        if not session.expect(b"wamos> "):
            return 1
        failure = session.halt()
        if failure:
            sys.stderr.write(f"FAIL: {failure}\n")
            sys.stderr.write(session.tail() + "\n")
            return 1
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
