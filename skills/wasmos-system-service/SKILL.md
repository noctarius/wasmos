---
name: wasmos-system-service
description: Create, wire, and validate a new WASMOS system service (WASM or native) — the `.wap` model: an `initialize`/`async_initialize` entry that owns an event loop, service/class registration, capabilities in linker.metadata, build via a per-directory BUILD.py manifest (guest()/native() + install()), placement on the mounted FS, and startup via sysinit `.rc` (start/spawn/wait-svc) or a device-manager rule. Use when adding a service under src/services/.
---

# WASMOS System Service

## Overview

A service is a `.wap` package under `src/services/<name>/`, placed on the mounted
FS at `/wasmos/system/services/<name>.wap` (or in the initfs image), and started by
`sysinit` (`scripts/system/sysinit.rc`) or a device-manager rule. It exports a
single entry that **owns its own event loop** and registers itself with the
process manager. WASM services (`native = false`) export `initialize`; native
services (`native = true`) export `initialize` (blocking) or `async_initialize`
(coroutine).

Legacy patterns that are GONE — do not use them:
- `foo_step(...)` "called repeatedly by the PM process runner" — **there is no PM
  step-runner**; a service runs its own loop.
- spawn by name via `PROC_IPC_SPAWN_NAME` (opcode `0x204` still defined but has
  zero users) — spawn is **path-based** (`PROC_IPC_SPAWN_PATH` / `_SYNC`).
- "extend the FS service to scan `\SYSTEM\SERVICES`" — PM reads a specific `.wap`
  by absolute VFS path; nothing scans a directory.

## Workflow

1. Author the source + entry (WASM `initialize`, or native blocking/async).
2. Register the service; run a blocking/event-loop (never busy-spin).
3. Declare `linker.metadata` (package + capabilities + entry-arg bindings).
4. Add a `BUILD.py` (`guest(...)`/`native(...)`); list the dir in `src/services/BUILD.py`.
   A service the boot can do without (sysinit starts it `if -f`) gets a Kconfig
   switch: `config WASMOS_SVC_<NAME>` in a `Kconfig` beside it, `rsource`d from
   `src/services/Kconfig`, named by `CONFIG` in its `BUILD.py`
   (`docs/BUILD_SYSTEM.md` Section 7); tests of it carry `requires_package`.
5. Place the `.wap` on the FS (initfs.toml and/or ESP).
6. Start it from `sysinit.rc` (or a device-manager rule); verify in QEMU.

## Step 1: Source + entry

Under `src/services/<name>/`. Three flavors (examples cited):

- **WASM** (`native = false`) — `src/services/cli/cli.c:2444`:
  ```c
  WASMOS_WASM_EXPORT int32_t initialize(void) {
      int32_t proc_endpoint = wasmos_startup_proc_endpoint();   // from spawn-info
      for (;;) { /* own state machine; blocks in wasmos_ipc_recv_message */ }
  }
  ```
  The entry takes NO parameters. PM calls every entry with an argument count of
  zero.
  (`WASMOS_WASM_EXPORT` = `src/libc/include/wasmos/imports.h:13`; endpoint via
  `wasmos_startup_proc_endpoint()`, `src/libc/include/wasmos/startup.h`.)

- **Native blocking** (`native = true`, ELF entry `-e initialize`) —
  `src/services/font_service/font_service.zig:1101`:
  `int initialize(wasmos_driver_api_t* api)` — `api` is the only argument;
  startup values (PM endpoint, module count/index, argv) come from
  `api->spawn_info()`. Everything goes through the `wasmos_driver_api_t` vtable (`console_write`, `ipc_recv`,
  `ipc_wait`, `spawn_info`, `proc_notify_ready`, …); the loop blocks with
  `api->ipc_wait(...)` at idle.

- **Native async** (`native = true`, ELF entry `-e async_initialize` provided by
  libsys) — `src/services/net_stack/net_stack.c:2929`: define a
  `wasmos_sys_native_async_service_config_t wasmos_async_service` and a root
  `int32_t wasmos_async_main(wasmos_driver_api_t*, wasmos_native_coroutine_runtime_t*, void*)`;
  cooperate with `wasmos_native_coroutine_yield()`.

**Liveness rule (hard):** never busy-spin — block on `ipc_wait` /
`ipc_select_wait` / `ipc_select_listen`, or yield a coroutine
(`[[feedback_no_busy_spin_prefer_event_loops]]`).

## Step 2: Register + receive/reply (libsys)

WASM helpers in `src/libc/include/wasmos/ipc.h`:
- `ep = wasmos_ipc_create_endpoint()`.
- Register by name: `wasmos_svc_register(proc_ep, ep, "font", req_id)` (`ipc.h:230`).
- Or by virtual class + instance: `wasmos_svc_register_class(proc_ep, ep, name, class, instance, req_id)` (`ipc.h:184`).
- Announce liveness: `wasmos_sys_notify_ready(proc_ep, ep)`
  (`src/libsys/wasm/include/wasmos/libsys.h:435`) — a synchronous (`start`) parent
  blocks until this arrives.
- Request/reply: `wasmos_ipc_call(dest, src, type, req_id, a0..a3, &reply)`
  (`ipc.h`, blocking); one-way `wasmos_ipc_send`; receive a whole message
  in one host call with `wasmos_ipc_recv_message(ep, &msg)` (blocking) or
  `wasmos_ipc_try_recv_message` / `wasmos_ipc_try_recv_batch` (not blocking).
  `wasmos_ipc_select_one` + `wasmos_ipc_last_field` take one host call for the
  receive and one more per field; new code does not use them.
- Discovery (client side) does NOT retry internally — either loop with
  `wasmos_sched_yield` (`sysinit/init.c:286`) or, better, subscribe to the
  `SVC_IPC_CLASS_EVENT` push (`net_stack.c:159`).

Native services use the same semantics through the vtable + Zig/C libsys wrappers
(`sys.svcRegister`, `sys.NativeEventLoop`/`eventLoopPoll`,
`wasmos_sys_native_event_loop_*`).

## Step 3: `linker.metadata`

Real example (`src/services/net_stack/linker.metadata`):
```toml
version = 1
[package]
# aot = true            # add for WASM/AOT services (cli, vt, fs_manager, sysinit)
name  = "net-stack"
entry = "initialize"    # async native links -e async_initialize
kind  = "service"
native = true           # true = native ELF; false = WASM/AOT
[resources]
stack_pages = 16
heap_pages  = 512       # for WASM services this sizes the WARP reserved linmem slot
[deps]                  # peers by name or "class:<name>"; data only, never gates start
needs    = []           # hard: cannot work without it (cycle-checked at build time)
wants    = ["fs.vfs", "class:net.ifc"]  # soft: used when present
provides = []           # names/classes this service registers
[[capabilities]]
name  = "ipc.basic"     # or "system.control" (cli, fs_manager)
flags = 0
```

## Step 4: Build (BUILD.py)

Per-service `BUILD.py` manifest, using the helpers in
`scripts/buildgen/wasmos_rules.py` (API reference: `docs/BUILD_SYSTEM.md` §12):
- WASM (C, C++, Zig, Rust, Go, AssemblyScript): `guest(b, name, sources,
  lang="c")` compiles through the staged SDK driver, links with the directory's
  `linker.metadata` (entry, `[link]` memory sizes), and packs `<name>.wap`; under
  WARP an `aot = true` manifest is AOT-compiled and bundled. An async WASM
  service lists `src/libsys/wasm/service_async_entry_wasm.c` among its sources
  (`src/services/logger/BUILD.py`).
- Native C: a native service runs in ring 3 / EL0
  (`docs/architecture/11-ring3-isolation-and-separation.md`, "Native Service
  Isolation"). Compile every object -- the assembly included -- with
  `b.toolchain("native").compile(..., flags=[..., *NATIVE_RING3_CFLAGS])`
  (`-fPIE`: the image is linked above 4 GiB), then
  `native(b, name, objs, entry=..., ring3=True)`. That links the libsys_native
  start file (`src/libsys/native/native_start.c` + `native_start_<arch>.S`)
  first as the ELF entry (`-e _wasmos_native_start`), binds the manifest's
  entry with `--defsym=wasmos_native_entry=<entry>`, links `-static` at
  `NATIVE_RING3_IMAGE_BASE` (`MM_USER_IMAGE_BASE`), and packs the `.wap`
  without AOT, tagged `--native-abi ring3`. The start file fills the
  `wasmos_driver_api_t` from the system-call wrappers, so every table call is
  a system call. `src/services/net_stack/BUILD.py` links with
  `entry="async_initialize"` and compiles the libsys native runtime objects
  (`ipc_future_native.c`, `service_async_entry_native.c`, `heap_native.c`)
  and the native coroutine runtime (`src/shared/coroutines/coroutines_native.c`,
  `coroutines_core.c` with `WASMOS_COROUTINES_RUNTIME_NATIVE`, and
  `coroutines_<arch>.S`; `scripts/buildgen/coroutines_sources.py`) beside
  lwIP/mbedTLS. `native()` without `ring3=True` builds for the ring-0 loader,
  which only the test probe `examples/r0probe.wap` still uses; it is removed
  with that loader (#175).
- Native Zig: `zig_object(..., pie=True)` compiles the Zig root module to a
  position-independent object for the target architecture, linked with the C
  objects (compiled as above) through `native(..., entry="initialize",
  ring3=True)` (`src/services/font_service/BUILD.py`,
  `src/services/gfx_compositor/BUILD.py`; the latter writes a generated
  `build_options` Zig module from Kconfig with `b.write_file`). Zig 0.17 has no
  `@cImport`: put the service's C includes in one `<service>_imports.h`, turn it
  into a module with `translate_c(...)`, and take `libsys` from
  `native_libsys_modules(...)`.

`install(b, "system/services/<name>.wap", wap)` stages the package on the
system volume `/wasmos` (Step 5). Add the directory name to `b.subdir(...)` in `src/services/BUILD.py`;
`build.ninja` regenerates on the next `ninja` run.

## Step 5: Place the `.wap` on the FS

Services load by absolute VFS path (no directory scan). Place via:
- **initfs image** (early/RAM): add to `scripts/initfs.<arch>.toml`
  (`path = "system/services/<name>.wap"`, `source = "<name>.wap"`); built into
  `out/<dir>/initfs.img`. The initfs step finds `<name>.wap` by name in the
  build directory, so an initfs-only service has no `install(...)` call.
- **System volume** (`/wasmos`, WFS): `install(b, "system/services/<name>.wap", wap)`
  stages it; the `esp` target (part of the default build) copies it to
  `out/<dir>/wasmos/system/services/<name>.wap`, which `wasmos.img` carries.
  The ESP holds only the bootstrap set (doc 42).

## Step 6: Startup wiring

Add the service to `scripts/system/sysinit.rc` (run by sysinit via the wasmos
script engine, `src/services/sysinit/init.c:340`):
- `spawn <path>` — fire-and-forget; sends `PROC_IPC_SPAWN_PATH` (autoreap).
- `start <path>` — synchronous; sends `PROC_IPC_SPAWN_PATH_SYNC` and blocks until
  the child sends `PROC_IPC_NOTIFY_READY`.
- `wait-svc <name>` — block until a dependency registers (ordering).
- `if -f <path> then … endif`, `echo`, `export`, `exec`.

```
start /wasmos/system/services/vt.wap
if -f /wasmos/system/services/fontsvc.wap then
    start /wasmos/system/services/fontsvc.wap
endif
spawn /wasmos/system/services/gfxcomp.wap
wait-svc gfx
start /wasmos/system/services/cli.wap
```

For very-early bring-up (before sysinit), use a device-manager rule instead
(`scripts/initfs/devmgr/rules/default.<arch>.rules`, e.g.
`SUBSYSTEM=="boot", RUN+="system/services/net_stack.wap"`). The kernel itself
path-spawns only `sysinit` (`src/kernel/kernel_init_runtime.c:393`).

## Step 7: Verify

```sh
./configure out/warp-smp configs/x86_64_warp_smp_defconfig
ninja -C out/warp-smp run-qemu-test
```
Confirm the service's ready log and endpoint registration; exercise its IPC from a
client. Remove debug markers before committing.

## Guardrails
- Shadow-stack and `[link]` memory traps (a 4 KiB local overflows as "Could not
  extend linear memory"; `max_memory` must exceed `initial_memory`):
  `skills/wasmos-wasm-driver/TRAPS.md`.
- Never busy-spin; block on a select set / `ipc_wait`, or yield a coroutine.
- Keep `libc`/`libsys` and their per-runtime wrappers in sync (repo rule).
- Never modify `libs/warp`.
- Prefer class registration + discovery (`svc.class`) over hardwired names.
- The wasm libc `printf` has no `%.*s`: it prints the directive literally and
  shifts every later argument. Host tests do not catch it; copy into a
  terminated buffer instead.
- Zero a `wasmos_sys_svc_watch_t` (and any watch record) before its first start.
- A `wasmos_sys_event_loop_t` pumped from ANOTHER loop must give up its own
  select set (`select_id = -1`), or `event_loop_poll` parks on it.
- A client whose loop is pumped only by its own requests never sees a peer's
  `WASMOS_IPC_HANGUP` once that peer is dead: pump pushed messages from the
  idle wait too. Restarting the peer under the supervisor is what exposes it.
