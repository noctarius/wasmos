---
name: wasmos-debugging
description: Debug a WASMOS boot or runtime failure — QEMU paused under GDB, early breakpoints, triage recipes for spawn loops, FS relay, faults/triple faults and scheduler stalls, temporary marker-log rules, QEMU session hygiene, ESP artifact sanity checks, and the post-fix regression rerun. Use when a boot hangs, faults, reboot-loops, or a service/driver fails to come up.
---

# WASMOS: Debugging Boot and Runtime Failures

## Debug playbook

Prefer this order when debugging boot/runtime failures:

1. Reproduce with `ninja -C out/default run-qemu-test`.
2. Add minimal marker logs at one boundary only (caller or callee, not both
   everywhere).
3. If the cause is still unclear, switch to paused QEMU + GDB and inspect the
   first failing transition.
4. Remove temporary debug logs after the fix is verified.

Keep debug edits small and reversible; do not mix refactors with diagnostics.
If output volume explodes, remove or limit noisy markers immediately — log
storms hide the root cause and change timing.

## QEMU + GDB

Default flow for non-ring3/kernel bring-up debugging.

- The kernel is built at `-O2` by default (`WASMOS_KERNEL_OPT_O2`): GDB shows
  `<optimized out>` locals, inlined frames and out-of-order stepping. For a
  line-by-line session give the tree a debug build first:
  `./configure out/default --set WASMOS_KERNEL_OPT_O0=y` (or a separate
  build directory, one per configuration). A bug that only reproduces at
  `-O2` is debugged at `-O2`: `disassemble /s` and `info locals` still work.
- Prepare the ESP, the system volume and the kernel: `ninja -C out/default`
- Launch QEMU paused with gdbstub: `ninja -C out/default run-qemu-debug`,
  which attaches every disk the boot needs. By hand (default boot tree), the
  read-only ESP and the system volume `/wasmos`, without which init panics
  `init_no_system_mount`:
  `qemu-system-x86_64 -m 512M -serial mon:stdio -drive if=pflash,format=raw,readonly=on,file=/opt/homebrew/share/qemu/edk2-x86_64-code.fd -nographic -drive format=raw,snapshot=on,file=fat:/Volumes/git/wasmos/out/default/esp -drive if=none,id=wasmos0,format=raw,snapshot=on,file=/Volumes/git/wasmos/out/default/wasmos.img -device virtio-blk-pci,drive=wasmos0,addr=0x19 -S -gdb tcp::1234`
- Attach GDB to symbols: `gdb -q out/default/kernel.elf`, then
  `target remote :1234`.
- Early breakpoints (non-ring3):
  `b kmain`, `b process_manager_entry`, `b pm_handle_spawn_path`,
  `b pm_fs_read_blob_for_spawn`, `b wasmos_ipc_recv`,
  `b x86_page_fault_handler`, `b x86_exception_panic_frame`
- If reboot loops hide the first fault, run QEMU with
  `-no-reboot -d int,cpu_reset -D /tmp/qemu.log` and inspect `/tmp/qemu.log`
  for the first exception chain (for example `#PF -> #DF -> Triple fault`).
- Ring 3: `ninja -C out/default run-qemu-ring3-test` configures and builds
  `out/default/ring3`; use `out/default/ring3/esp` +
  `out/default/ring3/kernel.elf` in the same paused QEMU/GDB flow.

### GDB commands

- One-time setup: `set pagination off`, `set confirm off`,
  `set print pretty on`
- Inspection: `bt`, `info registers`, `x/16i $rip`, `frame 0`, `p <expr>`,
  `x/s <ptr>`, `finish`, `c`
- Repeated failures: break at handler entry, print key args/fields, `continue`.
  For IPC, inspect `type`, `request_id`, `source`, `arg0..arg3` at each hit.

## Fast failure triage

- **Spawn/service startup loops** — breakpoints `process_manager_entry`,
  `pm_handle_spawn_path`, `pm_fs_read_blob_for_spawn`, `pm_recv_fs_reply`.
  Check request/reply IDs, `IPC_EMPTY` handling, and whether PM sends explicit
  error responses.
- **FS relay/path issues** — breakpoints `wasmos_ipc_recv`,
  `wasmos_fs_buffer_copy`, `wasmos_fs_buffer_write`,
  `pm_fs_read_blob_for_spawn`. Check who owns the active FS buffer context,
  borrow flags/source context, and peer-context clobbering during nested
  receives.
- **Fault/triple-fault paths** — breakpoints `isr_exception_13`,
  `isr_exception_14`, `x86_page_fault_handler`, `x86_exception_panic_frame`.
  Use `-no-reboot -d int,cpu_reset -D /tmp/qemu.log`.
- **Scheduler/liveness stalls** — breakpoints `process_yield`,
  `process_block_on_ipc`, `ipc_recv_for`. Check whether code is in a retry loop
  without a state transition or wake condition.

- **Anything else** (SMP-only races, corruption forensics, livelocks, CI reds,
  profiling host-call volume): read `TRAPS.md` in this skill.

## Marker logs

- Prefix every temporary diagnostic with a short tag (`[dbg-spawn]`,
  `[dbg-fs]`).
- Log only fields that disambiguate state: IDs (`pid`, `context_id`,
  `endpoint`, `request_id`), the operation (`type`), and one or two payload
  indicators (`len`, first bytes, status).
- Temporary markers never stay in a commit unless explicitly requested. Serial
  markers are also test input: CLI tests read the same serial stream.

## QEMU session hygiene

- Integration QEMU targets never run in parallel.
- Terminate a previous QEMU/GDB session before rerunning, to avoid stale state
  and port conflicts. Kill only the PIDs you started.
- When a run behaves differently after many retries, reset to a clean single
  run with no extra markers and no parallel sessions.

## Artifact/path sanity checks

- Before deep debugging, verify the staged trees hold the expected files: the
  ESP (`out/default/esp`) only the bootstrap set (EFI loader, `kernel.elf`,
  `kernel.cmdline`, `initfs.img`, `startup.nsh`), and the system tree
  (`out/default/wasmos`, formatted into `wasmos.img` and mounted at `/wasmos`)
  `system/drivers`, `system/services` and `apps`.
- For path-based spawn failures, verify both the path string the caller uses
  and the staged file path under `out/default/wasmos`.

## After the fix

Rerun `ninja -C out/default run-qemu-test` and confirm both that the original
failure is gone and that no new boot-stage regression appears later in the
startup chain.
