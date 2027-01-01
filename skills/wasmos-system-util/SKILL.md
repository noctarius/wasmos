---
name: wasmos-system-util
description: Create, wire, and validate a new WASMOS system utility — a one-shot CLI tool (`.wap`, kind="app") under src/utils/ that reads its arguments, does its work via libc (stdio/FS) and service IPC, then exits. Covers the main()/crt1.o entry, arg parsing, service-client IPC, linker.metadata, build via a BUILD.py manifest (guest() + install()), placement on the system volume under /wasmos/system/utils, and CLI PATH resolution. Use when adding a tool under src/utils/ (cat, ip, host, ps, curl, …).
---

# WASMOS System Utility

## Overview

A utility is a **one-shot** program (a `.wap` with `kind = "app"`) under
`src/utils/<name>/`, run on demand from the CLI. Unlike a service it does **not**
register an endpoint or run a forever loop — it reads its arguments, does
its work (libc stdio + FS, and IPC *as a client* of services), returns an exit
code, and the process exits. Examples: `src/utils/{cat,ip,host,ps,curl,date,
sysinfo,explorer,sched_info}`.

Contrast with `skills/wasmos-system-service` (long-lived: exports `initialize`,
registers a service, owns an event loop). A util is the opposite: short-lived,
unregistered, `int main()`.

## Workflow

1. Author `src/utils/<name>/<name>.c` as an ordinary `int main(void)`.
2. Read args, do work via libc (stdio/FS) and — if needed — service IPC as a client; return an exit code.
3. Declare `linker.metadata` (`kind = "app"`, `entry = "wasmos_main"`).
4. Add a `BUILD.py` with `guest(...)`; list the dir in `src/utils/BUILD.py`.
5. `install(...)` the `.wap` at `system/utils/<name>.wap` on the system volume
   (`/wasmos/system/utils/<name>.wap`).
6. Run it from the CLI (typed by name via PATH); verify in QEMU.

## Step 1: Author `main()`

Write an ordinary C program with `int main(void)`. The SDK driver
(`wasmos-clang`) links `crt1.o` (built from `src/libc/src/startup.c`) into every
package whose manifest `entry` is `wasmos_main`; it supplies the actual
`wasmos_main` export, which calls `main()` and `proc_exit`s with its return value — so you never write
`wasmos_main` or `proc_exit` yourself. Real example `src/utils/host/host.c:58`:

```c
#include "wasmos/startup.h"
/* ... */
int main(int argc, char** argv) {   // argv[1] is the first argument
    /* parse argv, do work, print, return an exit code */
    puts("...");           // libc stdio → stdout (routed to the CLI/VT)
    return 0;              // crt1.o turns this into proc_exit(0)
}
```

## Step 2: Args, I/O, and service IPC (as a client)

- **Args** arrive as a list (each argument NUL-terminated, exactly as the
  spawner sent it) and `crt1.o` hands it to `main(argc, argv)`: an argument may
  hold spaces, so take `argv` and never re-split text yourself (see
  `mkdir.c`). The shell has already applied quoting (`wasmos/args.h`).
  `wasmos_startup_args` gives the arguments joined by spaces, which loses the
  spaces inside one; it is for `key=value` scanners only. Older tools still
  tokenize it (`host.c` `first_token`) -- #545 converts them.
- **Output/FS** use libc: `puts`/`printf` to stdout, and `open`/`read`/`write`
  for files (e.g. `cat`, `curl -o`).
- **Talk to a service as a client** — look it up and call it; do NOT register or
  loop. `host` looks up `net.stack` and issues a resolve request; use
  `wasmos_svc_lookup(...)` (`src/libc/include/wasmos/ipc.h:238`) then
  `wasmos_ipc_call(dest, src, type, req_id, a0..a3, &reply)` (`ipc.h:93`).
- Return non-zero on error (the exit code is observable by the CLI).

## Step 3: `linker.metadata`

Real example (`src/utils/host/linker.metadata`) — note `kind = "app"`:
```toml
version = 1
[package]
name  = "host"
entry = "wasmos_main"     # provided by crt1.o
kind  = "app"
native = false
aot = true
[resources]
stack_pages = 16
heap_pages  = 16          # utils are small and short-lived; keep these modest
[[capabilities]]
name  = "ipc.basic"       # add more only if the tool needs them
flags = 0
```
Most utils need only `ipc.basic` (they reach hardware indirectly, via a service).

## Step 4: Build (BUILD.py)

Per-util `BUILD.py` manifest using `guest()` from
`scripts/buildgen/wasmos_rules.py` (`src/utils/host/BUILD.py`):
```python
from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "host", [b.src("host.c")])
    install(b, "system/utils/host.wap", wap)
```
`guest()` compiles through the staged SDK driver, links with the directory's
`linker.metadata` (entry, `[link]` memory sizes), and packs `<name>.wap`; under
WARP an `aot = true` manifest is AOT-compiled and bundled. Add the directory name
to `b.subdir(...)` in `src/utils/BUILD.py`; `build.ninja` regenerates on the
next `ninja` run. Non-C utils pass `lang=` (`"zig"`, `"rust"`, `"go"`, `"as"`);
a single-file AssemblyScript tool uses `asc_tool(b, name, source, wasm)`
(`src/utils/date/BUILD.py`).

Every utility the boot does not run has a Kconfig switch: a `Kconfig` beside
the manifest defining `config WASMOS_UTIL_<NAME>` (`default y`, plus
`depends on` the services it cannot work without), `rsource`d from
`src/utils/Kconfig`, and `CONFIG = "WASMOS_UTIL_<NAME>"` at the top of its
`BUILD.py` (`docs/BUILD_SYSTEM.md` Section 7). An integration test that runs it
skips by itself when it is switched off.

## Step 5: Place the `.wap` on the system volume

Utilities live at `/wasmos/system/utils/<name>.wap`. The `install(b,
"system/utils/<name>.wap", wap)` call in Step 4 stages it; the `esp` target
(part of the default `ninja -C out/<dir>` build) copies it to
`out/<dir>/wasmos/system/utils/`, which `wasmos.img` carries. (No `sysinit.rc` entry — utilities are on-demand,
not boot-started.)

## Step 6: Run + verify

The CLI resolves a bare command name through its `PATH`
(`/wasmos/apps:/wasmos/system/services:/wasmos/system/drivers:/wasmos/system/utils`,
then the `/examples` directories where the examples volume is built;
`CLI_DEFAULT_PATH`, `src/services/cli/cli.c`) and path-spawns the `.wap` with the typed argument
string. So:
```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig
ninja -C out/warp-smp run-qemu-test    # boot gate
ninja -C out/warp-smp run-qemu         # interactive session
# then in the guest CLI:
#   host example.com
#   cat /wasmos/system/net/interfaces
```
Confirm the tool's output and exit; remove debug markers before committing.

## Guardrails
- A util is a **client**: never `wasmos_svc_register`; never run a forever loop —
  do the work and `return`.
- Keep `libc`/`libsys` and their wrappers in sync (repo rule).
- Never modify `libs/warp`.
- Use distinct/named error codes and a meaningful non-zero exit on failure.
