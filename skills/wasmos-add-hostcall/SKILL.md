---
name: wasmos-add-hostcall
description: Add a new WASM host call (wasmos.* / wasi / env import) to WASMOS and regenerate the ABI. Covers the single-source-of-truth IDL (abi/hostcalls.yaml), the generator (scripts/gen_abi_hostcalls.py), the parts that are generated (the kernel tables + the C/Rust/Go/Zig/AS guest bindings + docs) vs. still hand-written (the two kernel wrapper bodies), and how to validate on both runtimes. Use whenever adding, changing, or retiring a wasmos host call.
---

# WASMOS: Add a Host Call

## Overview

A "host call" is a function the kernel exports to WASM guests (module `wasmos`,
plus a couple of `wasi_snapshot_preview1` / `env` imports). Historically each new
host call meant editing 5–8 places in lock-step (the `HC_*` enum, the WARP
`WASMOS_SYMBOLS` table, the WARP ring-3 dispatch, the WARP AOT symbol table, the
wasm3 link table + m3 signature string, and per-language client stubs).

**Those surfaces are now generated from one file, `abi/hostcalls.yaml`.** You edit
the IDL, regenerate, and write only the two kernel wrapper *bodies* (WARP + wasm3)
and the user-space client binding. See
`docs/architecture/34-abi-idl-and-error-model.md` for the design.

Generated from the IDL (do **not** hand-edit — they carry a `GENERATED` banner):

| Generated file (`abi/generated/c/`) | Consumed by |
|---|---|
| `wasmos_hostcall_ids.h` (`HC_*` enum) | `src/kernel/include/warp_ring3.h` |
| `wasmos_symbols_warp.inc` (`WASMOS_SYMBOLS`) | `src/kernel/warp/link.cpp` |
| `wasmos_link_wasm3.inc` (`WASMOS_WASM3_LINKS`) | `src/kernel/wasm3/link.c` |
| `wasmos_ring3_dispatch.inc` (`warp_ring3_dispatch_table`) | `src/kernel/warp/link.cpp` |
| `wasmos_symbols_aot.inc` (`WASMOS_AOT_SYMBOLS`) | `src/tools/warp_aot/warp_aot.cpp` |

Also generated — the guest import bindings for all five languages (one entry per
`wasmos` call incl. aliases, with the call's `doc:` as a comment):

| Generated file | Idiom |
|---|---|
| `abi/generated/c/wasmos_imports.h` | `extern … WASMOS_WASM_IMPORT` (included by `api.h`) |
| `abi/generated/rust/wasmos_imports.rs` | `#[link(wasm_import_module="wasmos")] extern` |
| `abi/generated/go/wasmos_imports.go` | `//go:wasmimport wasmos <sym>` |
| `abi/generated/zig/wasmos_imports.zig` | `pub extern "wasmos" fn … callconv(.c)` |
| `abi/generated/assemblyscript/wasmos_imports.ts` | `@external("wasmos", …)` |

Still hand-written (the generator emits references/decls; you supply the logic):
- the WARP wrapper body `warp_<name>(...)` in `src/kernel/warp/link.cpp`;
- the wasm3 wrapper body `wasmos_<name>(...)` in `src/kernel/wasm3/link.c`.

The C client is generated too: `src/libc/include/wasmos/api.h` is now its struct
typedefs + `#define`s + the two native-only `mutex_*` decls + a relative
`#include` of `wasmos_imports.h`. It keeps ergonomic typed signatures via the
per-param `c_type:` override (see Step 1). `--verify-source` guards any decl
still hand-written under `src/libc`/`src/libsys` against IDL drift.

## Workflow

1. Add the entry to `abi/hostcalls.yaml`.
2. Regenerate and verify.
3. Write the two kernel wrapper bodies (WARP + wasm3).
4. (Optional) add an ergonomic libc/libsys wrapper around the generated import.
5. Build and boot both runtimes.

## Step 1: Add the entry to `abi/hostcalls.yaml`

Append the entry at the **end of the list**. Ids are not written in the IDL: the
generator numbers entries by position, which is the ring-3 syscall number
(`RAX = 0x100 + id`) **and** the AOT rebind index in both WARP tables. Never
insert in the middle or reorder -- that renumbers every later call. Removing an
entry shifts everything after it, a whole-world change (see the header of
`abi/hostcalls.yaml` for the rules).

Any change to the table -- an added, retired or re-signatured entry -- changes
`WASMOS_HOSTCALL_ABI_TAG` (`wasmos_hostcall_ids.h`, a hash of the AOT table).
Every in-tree package is repacked with the new tag on the next build; a package
built by another tree keeps its old tag and the kernel runs its AOT binary's
bytecode instead (`AOT binary compiled against another host-call table`). That
is the intended outcome, not a regression to work around.

```yaml
  - name: my_call       # appended last; its id is its position
    returns: status    # status (0/named-negative rc) | value (datum, -1 err) | void
    doc: |             # emitted as a comment into every language stub — REQUIRED
      One-line-or-more description: what it does, the params' roles, and the
      return convention (what success means + the failure code family).
    params:
      - { name: endpoint, kind: handle }        # an id (endpoint/buffer/pid/...)
      - { name: buf,      kind: out, len: len }  # linmem the call WRITES; len bounds it
      - { name: len,      kind: scalar }         # a plain value
```

Param `kind`:
- `scalar` — a plain value.
- `handle` — an id (endpoint, buffer_id, pid, …).
- `ptr` — a linear-memory offset used as a mapping window; `len` names its bound.
- `buf` — a `(ptr, len)` the call READS; `len` names the length param.
- `out` — a `(ptr, len)` the call WRITES; `len` names the bound. An `out` with
  no length param gives a fixed size instead: `bytes: N`. One of the two is
  required (the generator refuses neither). The extent is load-bearing: the
  generated dispatch of both runtimes refuses the call with
  `WASMOS_ERR_KERNEL_BAD_POINTER` when it overlaps one of the caller's read-only
  borrow windows, before your body runs (docs/architecture/12, "Read-only
  windows"). A body that writes more than the declared extent writes past the
  check -- into a read-only window that is a kernel fault. For a struct
  `c_type`, `bytes:` must be its wasm32 size; the generated C header asserts it.
  Never write guest memory a param does not declare as `out`.

Notes:
- `doc:` is expected on every host call — it is the single source for the
  documentation emitted into all five language stubs; do not duplicate it in api.h.
- `module` defaults to `wasmos`; set `env` or `wasi_snapshot_preview1` for those.
- `runtimes` defaults to `[warp, wasm3]`; set `[warp]` for a WARP-only call.
- Alias of an existing call: `{ name: my_alias, alias_of: my_call }` (it takes a position like any entry).
- `c_type:` on a param overrides the C client stub's type (default `int32_t`);
  use it to keep an ergonomic typed signature — `const char*`, `uint64_t*`, or a
  struct pointer whose typedef `api.h` declares before the generated `#include`
  (e.g. `wasmos_physmem_stats_t*`).
- Rare: if the wasm3 wrapper takes a pointer param as a raw `i32` offset
  (resolved by hand) instead of an m3-translated `*`, mark that param
  `wasm3: i32` so the generated m3 signature matches.

## Step 2: Regenerate and verify

```sh
python3 scripts/gen_abi_hostcalls.py            # regenerates abi/generated/{c,rust,go,zig,assemblyscript}/*
python3 scripts/gen_abi_hostcalls.py --check    # confirm generated files match the IDL
python3 scripts/gen_abi_hostcalls.py --verify-source  # kernel tables self-skip; guards the C api.h decls
```

Requires PyYAML (`pip install pyyaml`). The generator validates ids (unique,
dense, ordered) and refuses gaps/duplicates. `--check` and `--verify-source` are
both wired into the `quality` lint target, so a stale checked-in generated file —
or a C `api.h` decl that names a non-existent host call or has the wrong arity —
fails CI. Commit the regenerated `abi/generated/` files alongside the IDL.

## Step 3: Write the two kernel wrapper bodies

The generated tables reference `warp_<name>` and `wasmos_<name>`; if either body
is missing or has the wrong arity, the kernel build fails (that mismatch is the
drift guard).

WARP — `src/kernel/warp/link.cpp`. Signature is `N` `uint32_t` params + a trailing
`void* ctx_`. Resolve any linmem pointer/`buf`/`out` param with
`warp_mem(ctx_, offset, len)` (do the bounds check); return `uint32_t`.

```c
static uint32_t warp_my_call(uint32_t endpoint, uint32_t buf, uint32_t len, void* ctx_) {
    uint8_t* p = static_cast<uint8_t*>(warp_mem(ctx_, buf, len));
    if (!p) return (uint32_t)WASMOS_ERR_INVAL;   // see abi/generated/c/wasmos_status.h
    /* ... */
    return 0;
}
```

wasm3 — `src/kernel/wasm3/link.c`. Use the m3 raw-function convention; m3 translates
`*` pointer args to host pointers for you.

```c
m3ApiRawFunction(wasmos_my_call) {
    m3ApiReturnType(uint32_t);
    m3ApiGetArg(uint32_t, endpoint);
    m3ApiGetArgMem(uint8_t*, buf);
    m3ApiGetArg(uint32_t, len);
    /* ... */
    m3ApiReturn(0);
}
```

Do NOT touch the link tables/dispatch by hand — they are regenerated. Every
wasm3 "wasmos" host call is linked through `wasm3_hostcall_trampoline`
(`m3_LinkRawFunctionEx`, the table entry as userdata), which checks the `out`
ranges and marks the thread as inside a host call (`wasm3_trap.h`); a body must
not depend on `_ctx->userdata`. The
`ctx`/register placement in the ring-3 dispatch is computed by the generator.

## Step 4: (Optional) add an ergonomic wrapper

The raw client import is already generated in Step 2 — `wasmos_my_call(...)` is
available to C (via `api.h`), Rust, Go, Zig, and AssemblyScript with no further
edit. You only touch libc/libsys if you want a higher-level *wrapper* around the
raw import (e.g. packing a struct, a `(ptr, len)` convenience, ret/errno mapping).
If so, add it in the libc header and keep the per-runtime libsys variants in sync
(repo rule) — but the import declaration itself is not hand-written anymore.

## Step 5: Build and boot both runtimes

```sh
./configure out/wasm3-smp configs/x86_64_wasm3_smp_defconfig && \
  ninja -C out/wasm3-smp run-qemu-test                  # wasm3
./configure out/warp-smp configs/x86_64_warp_smp_defconfig && \
  ninja -C out/warp-smp run-qemu-test                   # WARP
```

Each runtime has its own build directory; `configure` seeds `.config` once, so an
existing directory keeps its runtime and the second run is just `ninja`.

A boot-to-`halt` on both backends exercises the generated tables and dispatch.
Also run `ninja -C out/wasm3-smp run-kernel-unit-tests`. Remove any debug
markers and commit the IDL + regenerated files + wrapper bodies together.

## Guardrails

- Never hand-edit `abi/generated/c/*` — regenerate from `abi/hostcalls.yaml`.
- Never reorder the list: ids are positions. Append new calls; a removal renumbers everything after it.
- Never modify `libs/warp` or `libs/wasm3`.
- The error/status vocabulary has its own IDL (`abi/errors.yaml`,
  `scripts/gen_abi_errors.py`); use `wasmos_status_t` / packed domain codes for
  return values rather than bare `-1`.
