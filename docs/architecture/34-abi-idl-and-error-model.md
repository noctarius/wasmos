# ABI IDL, Code Generation, and Error Model

> **Documentation status: Mixed reference and proposal.** The four IDL files,
> their generators, the checked-in generated files, the drift gates, and the
> error model (transport status, packed domain codes, the 40-byte error object)
> are implemented. Remaining proposals: generated marshalling of host-call
> parameters, typed RPC stubs beyond the `rtc` proof of concept, an ABI-version
> assertion in every variant, the cause chain on replies other than
> `PROC_IPC_SPAWN_WATCHED`, and turning the bare-`-1` scan into a hard failure.
> They are collected under *Rollout Plan*.

## Motivation

Three recurring costs, all rooted in hand-maintained mirrors of one logical
contract, led to this design. They describe the state before it:

- **N-site host-call edits.** A new `wasmos.*` host call had to be added, in
  sync, to the WARP symbol table (`src/kernel/warp/link.cpp`), the ring-3 numbered dispatch
  (`warp_ring3_dispatch`), the WARP AOT symbol table (`src/tools/warp_aot`), and
  the per-language stubs (C, Rust, Go, Zig, AssemblyScript).
- **ABI/opcode drift.** IPC opcodes lived in
  `src/drivers/include/wasmos_driver_abi.h` and were mirrored by prose tables in
  the architecture docs, with nothing binding the two.
- **Ad-hoc error handling.** Bare `-1` returns were common despite the
  named-error rule, and there was no consistent way to carry a lower layer's
  failure (for example a driver error) up through intermediate services to the
  client.

The remedy is one machine-readable contract per surface, with the variant sites
and reference tables generated from it and a check that they agree.

## The IDL

The checked-in YAML files under `abi/` are the sole source of truth. Each has one
generator:

| IDL                   | Generator                       | Owns |
|-----------------------|---------------------------------|------|
| `abi/hostcalls.yaml`  | `scripts/gen_abi_hostcalls.py`  | WASM host calls: names, order (= ids), parameters, documentation |
| `abi/opcodes.yaml`    | `scripts/gen_abi_opcodes.py`    | IPC opcodes: the positive `ipc_message_t.type` values |
| `abi/constants.yaml`  | `scripts/gen_abi_constants.py`  | Plain values a peer passes or interprets |
| `abi/errors.yaml`     | `scripts/gen_abi_errors.py`     | The transport status, the domain registry, and the domain codes |
| `abi/syscalls.yaml`   | `scripts/gen_abi_syscalls.py`   | Native system calls: numbers, parameters, results, documentation |

Output goes to `abi/generated/<lang>/` for C, Rust, Go, Zig, and AssemblyScript
and to `abi/generated/docs/` for the reference tables. It is checked in, so a
normal build needs neither PyYAML nor a generator run, and every file carries a
`GENERATED ... DO NOT EDIT` banner. `scripts/quality.sh` (`run_abi_gen_check`)
re-runs each generator with `--check`, which exits 2 when a checked-in file
differs from its IDL; without PyYAML the check is skipped, which is why the
quality workflow installs it.

### `abi/hostcalls.yaml`

Each entry declares `name`, `returns`, `params`, and `doc`, with optional
`module` (default `wasmos`) and `alias_of`. There is no `id` key:
**an entry's position in the list is its id**, the ring-3 syscall number
(`0x100 + id`), and its AOT rebind index, and the generator refuses an explicit
id. Order is therefore the ABI. A new call is appended; removing one shifts every
later id and requires rebuilding every guest. The AOT cache needs no clearing:
`warp_aot` embeds the table, so its binary and with it every `.cache/warp_aot`
key changes (`docs/BUILD_SYSTEM.md`, Section 8).

Generated into `abi/generated/`:

| File | Content | Included by |
|------|---------|-------------|
| `c/wasmos_hostcall_ids.h`       | the `HC_*` id enum, `HC_COUNT`, and `WASMOS_HOSTCALL_ABI_TAG` | `warp_ring3.h`, `wasmos_app.c`, `warp_aot.cpp` |
| `c/wasmos_symbols_warp.inc`     | the `WASMOS_SYMBOLS(LINK)` table | `src/kernel/warp/link.cpp` |
| `c/wasmos_ring3_dispatch.inc`   | `warp_ring3_dispatch_table()`, the argument-unpacking switch over the ids | `src/kernel/warp/link.cpp` |
| `c/wasmos_symbols_aot.inc`      | `WASMOS_AOT_SYMBOLS(LINK)`, an arity-matched stub per call | `src/tools/warp_aot/warp_aot.cpp` |
| `c/wasmos_imports.h` and `{rust,go,zig,assemblyscript}/wasmos_imports.*` | the guest import declarations, with `doc:` as a comment | `src/libc/include/wasmos/api.h` (C); the other languages per app |
| `docs/hostcalls.md`             | the host-call reference table | - |

The **wrapper body** of a call (`warp_<name>`) is hand-written; the generated
tables name it, so a missing body or a wrong arity fails the build. Only
`wasmos`-module calls get a client declaration; `wasi_snapshot_preview1` and
`env` imports are supplied by the toolchains.

The C declarations keep ergonomic typed signatures (`const char*`, `uint64_t*`,
struct pointers) via a per-param `c_type:` override; the default is `int32_t`,
since a wasm32 pointer crosses as an i32 offset. `src/libc/include/wasmos/api.h`
holds the struct typedefs and `#define`s and includes the generated header.
Hand-written declarations elsewhere in `src/libc` and `src/libsys` are guarded by
`gen_abi_hostcalls.py --verify-source`: every `WASMOS_WASM_IMPORT("wasmos", ...)`
must name a host call of matching arity. The exemptions are `mutex_try_lock` and
`mutex_unlock` (`C_CLIENT_ALLOWLIST`), which `api.h` declares although no kernel
link table exports them.

#### Parameter model

Every parameter carries a **kind**. All parameters are `i32` on the wire: a
wasm32 pointer is an offset into linear memory, and no host call takes a 64-bit
or floating-point value. The kinds:

- `scalar`: a plain value.
- `handle`: an opaque id (endpoint, buffer id, pid, select set). It documents
  intent; the wire form and the generated code are those of a scalar.
- `ptr`: a linear-memory offset without a stated extent (a futex word).
- `buf`: a guest range the call reads; `len:` names the parameter that bounds it.
- `out`: a guest range the call writes. It must state its extent, with either
  `len:` (a parameter name) or `bytes:` (a fixed size); the generator refuses an
  `out` with neither or both.

A parameter may also carry `c_type:` (above).

What the kinds generate is one check: before the body runs, the dispatch
refuses a call whose `out` range overlaps one of the caller's read-only
windows, with `WASMOS_ERR_KERNEL_BAD_POINTER`
([DMA Transfers](12-dma-transfers.md)). **Resolving and bounds-checking the
pointer stays in the hand-written body**: `warp_mem(ctx, off, len)`. A range
outside linear memory is `BAD_POINTER`. Generating that step,
so a body receives validated host pointers, is a proposal.

The arithmetic of those checks is the body's, and three rules hold for it
because each parameter is a guest-chosen 32-bit value:

- An `offset + len` bound is computed in 64 bits, or checked for overflow
  first: in 32 bits `offset = 0xFFFFFFFF, len = 1` wraps to 0 and passes
  (`block_buffer_check_range`, `src/kernel/block_buffer.c`).
- A zero-sized `out` is refused before `out_len - 1` is evaluated; the
  subtraction wraps to 0xFFFFFFFF otherwise (`hostcall_name_clamp`,
  `src/kernel/hostcall_buffer.c`).
- A call that copies a name or value into a guest buffer reports the TRUE
  length, not the clamped one, so the guest detects truncation; input that
  does not fit a kernel table (an environment key or value) is refused, never
  truncated (`kenv_set`, `src/kernel/kenv.c`).

A rule of this kind lives in one shared helper that the host-call bodies
call; a second hand-written copy of it is a defect.

`returns` is `status` (0 or a negative code), `value` (a datum `>= 0`, or a
negative code), or `void`. Larger results are returned through `out` parameters
rather than a struct by value.

Example entry:

```yaml
- name: xfer_buffer_read
  returns: status
  doc: |
    Copies `len` bytes from transfer buffer `buffer_id` ...
  params:
    - { name: buffer_id, kind: handle }
    - { name: dst, kind: out, len: len, c_type: "void*" }
    - { name: len, kind: scalar }
    - { name: offset, kind: scalar }
```

### `abi/opcodes.yaml`

Declares the IPC opcodes (positive `ipc_message_t.type` values) grouped by
subsystem, each with an optional `kind` (req/resp/error/notify) and `doc:`.
`scripts/gen_abi_opcodes.py` generates the per-subsystem C enums + subsystem-id
constants + a `wasmos_opcode_name(subsystem_id, type)` diagnostic lookup
(`abi/generated/c/wasmos_opcodes.h`), the per-language constants
(`abi/generated/{rust,go,zig,assemblyscript}/wasmos_opcodes.*`), and the
reference tables (`abi/generated/docs/opcodes.md`). Every consumer — the core
`wasmos_driver_abi.h` and the per-service headers `rtc_ipc.h`/`font_ipc.h`/
`gfx_ipc.h` plus `serial.c` — `#include`s the generated enums. `--verify-source`
compared the IDL with the hand-written enums while those existed; it skips a
header that includes the generated file.

### `abi/constants.yaml`

Declares the plain VALUES a peer passes or interprets — socket families and
types, flag bits, structure versions, size ceilings — grouped, each group with an
optional `bits: true` marking OR-able flags and a `doc:`.
`scripts/gen_abi_constants.py` generates one C enum per group
(`abi/generated/c/wasmos_constants.h`), the per-language constants
(`abi/generated/{rust,go,zig,assemblyscript}/wasmos_constants.*`), and the
reference tables (`abi/generated/docs/constants.md`).

This is the third axis, and it exists because the other two were generated for
every language while the values used WITH them were not: an app could name
`NET_IPC_SOCKET_OPEN` in Rust, Go, Zig or AssemblyScript but had to hard-code the
`2` and `1` it puts in the open descriptor, because the family and type were a C
enum only C could include. A value that crosses a language boundary belongs here;
a descriptor struct still stays hand-written in the per-service header, since
layout is not what this IDL expresses.

`--verify-source` skips in the same way as the opcode generator's.

Opcodes are **endpoint-scoped**, not a global namespace: distinct services reuse
the same value ranges on their own endpoints (`gfx` and `proc_manager` both at
`0x200`; `font` and `netdrv` both at `0xA00`; `0x223` is both a proc-broker and a
service-registry request). The generator refuses a duplicate value within a
subsystem, a duplicate symbol, and a gap in the subsystem ids; the `range:` key is
documentation and is not checked. Each service is its own subsystem, so the per-subsystem
enums preserve the reuse and the name lookup is subsystem-scoped (exact, not
best-effort). Negative `*_ERR_*` codes belong to `abi/errors.yaml`, not here;
flags and descriptor structs stay hand-written in the per-service headers.

The exception to endpoint scoping is a type **only the kernel sends**
(`sender: kernel`): the interrupt events `WASMOS_IPC_IRQ_EVENT_TYPE` and
`WASMOS_IPC_MSI_EVENT_TYPE`, `WASMOS_IPC_HANGUP`, and the watched-spawn events
`PROC_IPC_CHILD_READY` and `PROC_IPC_CHILD_EXITED`. `ipc_send_from` refuses a
guest send of such a type to any endpoint through the generated
`wasmos_opcode_kernel_only(type)`, so its value is reserved in every subsystem:
the generator refuses any other opcode that takes it, and the generated
reference tables mark it *kernel-only*.

Typed request/reply stubs are a proof of concept: an optional `rpc:`
block on a request opcode (`reply`/`error` opcodes + `request`/`reply_args`
arg-word names) generates a typed reply struct + reply-status decoder + a client
stub — a C **future** stub over the libsys ipc-future bridge
(`wasmos_rpc_wasm.h`) and an AS **synchronous** stub over `ipc.call`
(`wasmos_rpc.ts`). The two `rtc` requests are the only opcodes that declare it,
and nothing in the tree calls the stubs. Bit-level arg packing, the
transfer-buffer borrow/release ownership contract for payload-carrying opcodes, a
native runtime flavor, and consumer adoption are open.

### `abi/syscalls.yaml`

Declares the native system calls: what a ring-3 native process raises with
`int 0x80` or `svc #0`
([11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md)).
It is separate from `abi/hostcalls.yaml` because the two ABIs differ in kind: a
host call names guest memory by wasm32 linear-memory offset and its id is a
position in the link tables; a system call names memory by 64-bit user address
and its number is written in the IDL. Its output is C only: the kernel and the
C libc are the two parties.

An entry has a `name`, an explicit `number`, a `returns` kind (`status`,
`value`, `noreturn`), an optional `result2` naming the value returned in the
second result register, a `doc`, and up to six positional `params`:

| Param kind | Meaning | Generated check |
|------------|---------|-----------------|
| `scalar`, `handle` | a value; `type` `u32` (default), `i32` or `u64` | `u32`: the slot is zero above bit 31. `i32`: the slot is the sign extension of its low half. Otherwise `WASMOS_INVAL` |
| `ptr`      | a user address whose extent the body defines | none; the body validates |
| `buf`      | a user range the call reads, sized by `len:` (a parameter) or `bytes:` (fixed) | none; the body reads it through `mm_user_read` |
| `out`      | a user range the call writes, sized likewise | writable by the caller's context (`mm_user_range_permitted`), else `WASMOS_ERR_KERNEL_BAD_POINTER`, before the body runs |
| `ignored`  | a slot the kernel never reads | none |

`dispatch: manual` marks a call whose case is hand-written in
`src/kernel/syscall.c`; `wrapper: manual` or `none` one whose libc wrapper is
hand-written or absent; `caller: false` a call that needs no calling process
(it never answers `WASMOS_ERR_KERNEL_NO_CALLER`); `precheck: true` a call
whose hand-written `sys_native_<name>_check` the dispatch runs after the
argument-width checks and before any `out` range check, so the refusal of a
value precedes the refusal of a pointer.

`scripts/gen_abi_syscalls.py` generates:

| Output | Content | Consumer |
|--------|---------|----------|
| `abi/generated/c/wasmos_syscall_ids.h` | `wasmos_syscall_id_t`, `WASMOS_NATIVE_SYSCALL_ABI_TAG` | `src/kernel/include/syscall.h`, `src/libc/include/wasmos/syscall_native.h` |
| `abi/generated/kernel/wasmos_syscall_dispatch.inc` | `syscall_native_dispatch`: one case per `dispatch: generated` call | `src/kernel/syscall.c` |
| `abi/generated/kernel/wasmos_syscall_bodies.h` | prototypes of the bodies `sys_native_<name>` | `src/kernel/syscall_native.c` |
| `abi/generated/c/wasmos_syscall_wrappers.h` | `wasmos_sys_<name>` inline wrappers | `src/libc/include/wasmos/syscall_native.h` |
| `abi/generated/docs/syscalls.md` | the reference table | documentation |

The kernel-only output is under `abi/generated/kernel/`: the SDK sysroot ships
every header of `abi/generated/c/` (`scripts/sdk_stage.py`), and each of those
compiles on its own (`tests/test_sdk_headers.py`).
`wasmos_syscall_wrappers.h` included alone includes `wasmos/syscall_native.h`,
which brings the wrappers in after the declarations they need.

A body's prototype is generated, so a change to an entry's parameters fails the
kernel build until the body follows. The generator refuses a number at or above
`0x100` (the WARP host-call range), a number that is not above the previous
entry's, more than six parameters, and a `len:` that names no parameter.

**Numbers are append-only.** A number is never reused or changed; retiring a
call leaves its number unassigned.

### `abi/errors.yaml`

Declares the error vocabulary (see the error model below): the `transport` axis
and the `domains` registry with its codes. `scripts/gen_abi_errors.py` generates,
per language, the constants, the packed accessors, the decode lookups, the fixed
40-byte error object, and its chain helpers, plus the reference tables in
`abi/generated/docs/errors.md`.

Each language's value ABI is `abi/generated/<lang>/wasmos_status.{h,rs,go,zig,ts}`,
outside the `src/` format and lint scope so per-language formatters cannot fight
the byte-exact check. C, Rust, Go, and Zig declare the object as a C-layout
struct; AssemblyScript, which has none, gets functions over a pointer to the
40-byte block (`errorInit`, `errorWrap`, ...). The wrappers that move these codes
over IPC live in `src/libsys/{wasm,native}`, not in libc: errors are a
service-runtime concern.

**A code's value is its position** in its domain's list, starting at 1. New codes
are appended; inserting one renumbers every code after it. Domain ids are written
explicitly and are stable.

`abi/errors.lock` records every number the IDL has assigned: each transport
value, domain id and local code. Every generator run, `--check` included, refuses
an IDL that gives a recorded name a different number or drops it, naming each
such code; a run that passes rewrites the lock with the IDL's assignments, so an
appended code joins it. `--check` also reports a lock that lags the IDL as stale.
`tests/test_gen_abi_errors.py` exercises the guard.

## ABI version

Each IDL carries `abi_version: 1`. Of these only the error version reaches the
output, as `WASMOS_ABI_ERRORS_VERSION` in C, Rust, Zig, and AssemblyScript, and
nothing checks it.

The version that is enforced is the **host-call ABI tag**.
`WASMOS_HOSTCALL_ABI_TAG` is a 32-bit FNV-1a hash over every host call's module,
name, and stub signature in id order. `warp_aot` writes it beside each AOT binary,
the packer copies it into the `.wap`, and the kernel uses an AOT binary only when
its tag equals its own (`wasmos_app_aot_select`), because an AOT binary rebinds
its imports by position. A mismatch falls back to compiling the module at load.
Within one tree the variants cannot disagree: all of them are generated from one
IDL and the `--check` gate rejects a stale file.

`WASMOS_NATIVE_SYSCALL_ABI_TAG` is the same kind of hash over every native
system call's number, name, return kind, second result and parameter kinds. No
loader compares it yet: the kernel and the libc wrappers are built from one
tree, and a native `.wap` records no tag (#175).

A `static_assert` of a derived version in every variant's translation unit, which
would also catch a guest built against another tree's bindings, is a proposal.

## Error Model

The model is layered, following the Zircon transport/domain split with a
Mach-style packed, self-describing code so provenance survives propagation.

### Transport status

`wasmos_status_t` is the kernel/IPC-layer result space, one small global set
returned when a service, or the transport itself, fails:

| Name | Value | Meaning |
|------|-------|---------|
| `WASMOS_OK`          | 0  | success |
| `WASMOS_INVAL`       | -1 | invalid argument |
| `WASMOS_DENIED`      | -2 | capability or policy denied the operation |
| `WASMOS_FULL`        | -3 | destination queue is full |
| `WASMOS_NOENT`       | -4 | no such object or endpoint |
| `WASMOS_TIMEOUT`     | -5 | operation timed out |
| `WASMOS_NOMEM`       | -6 | out of memory |
| `WASMOS_UNSUPPORTED` | -7 | operation not supported |
| `WASMOS_PEER_GONE`   | -8 | peer process or endpoint no longer exists |
| `WASMOS_AGAIN`       | -9 | retryable: resource temporarily unavailable |

The kernel's older `ipc_result_t` (`IPC_ERR_*`, `src/kernel/include/ipc.h`) is
still a separate enum. Its values coincide with this axis, and static assertions
in that header keep them equal.

### Domain errors and the domain registry

Operation-level failures are namespaced. `abi/errors.yaml` holds a **domain
registry** — each subsystem (`fs`, `net`, `proc_spawn`, `devmgr`, …) is assigned a
stable numeric domain id in the YAML and nowhere else — and, per domain, its local
codes. The generator is the single authority for both, so two subsystems cannot
collide on a domain id and every language sees identical `(domain, code)`
constants.

A domain error is carried as one packed `int32_t`, the negative of
`(domain << 16) | code` (`WASMOS_ERR_MAKE`):

- `domain` — which subsystem produced it (from the registry); domain 0 (`none`)
  is reserved for success,
- `code` — domain-local error number, from 1.

`WASMOS_ERR_DOMAIN_OF` and `WASMOS_ERR_CODE_OF` take it apart, and
`WASMOS_ERR_NONE` is 0. The packed word occupies the argument word an error reply
assigns to its code; which word that is belongs to the opcode's contract
(`PROC_IPC_ERROR` uses arg1, `RTC_IPC_ERROR` arg0). A frame of the error object
adds an `origin`, the producing pid or context.

### Propagation policy

- **Default: pass-through with provenance.** Intermediate services forward a
  lower layer's `(domain, code)` unchanged. The client decodes the domain and
  code; where the reply carries frames, `origin` records which component failed.
- **Wrap only at deliberate abstraction seams.** Where a service must hide the
  lower detail, it re-maps to its own domain and keeps the lower error as the next
  frame of the cause chain, so diagnostic precision is not lost. Wrapping is the
  explicit exception, not the silent default.

This keeps subsystems decoupled (an `fs` code never leaks into `net`'s space)
while a driver's failure remains legible all the way to the client.

### Result representation

Transport and domain failure are distinct axes and are returned as distinct
values, not collapsed into one integer (that collapse is the `-1` ambiguity this
model removes — a dead peer and a real `NOENT` must be distinguishable):

The error is a single **fixed-size** object, always present in full — never an
optional or variable-length path (optional wire paths diverge; a fixed block
either carries a frame or carries zero there):

```c
#define WASMOS_ERR_CHAIN_DEPTH 4
#define WASMOS_ERR_FLAG_TRUNCATED (1u << 0)

typedef struct {                      /* 8 bytes                                */
    uint16_t domain;                  /* 0 = empty slot (terminates the chain)  */
    uint16_t code;                    /* domain-local error code                */
    uint32_t origin;                  /* producing pid/context (0 if none)      */
} wasmos_frame_t;
typedef struct {                      /* fixed 40 bytes, always carried in full */
    wasmos_status_t transport;        /* 4B  OK / TIMEOUT / DENIED / FULL / ...  */
    uint32_t        flags;            /* 4B  WASMOS_ERR_FLAG_TRUNCATED; rest rsvd*/
    wasmos_frame_t  chain[WASMOS_ERR_CHAIN_DEPTH]; /* 32B head-first             */
} wasmos_error_t;
```

The 4-frame chain is reserved unconditionally; unused frames are zero
(`domain == 0`). On the wire a reply that carries the object reserves the
`{flags, chain}` block (36 B); the caller fills `transport` from the receive
primitive. Static assertions pin both sizes.

Gating semantics are strict: `transport != OK` means the operation never ran and
the chain is undefined (do not read it); `transport == OK` means read the chain —
`chain[0].domain == 0` is success, otherwise `chain[0]` is the error head. Where a
result appears:

- **IPC replies** are the home of the full object. It
  decomposes naturally: `transport` is a property of the *receive* (the
  `wasmos_ipc_*` primitive reports whether a reply arrived at all), and the
  `{flags, chain}` block is carried *inside* the reply. Four argument words
  hold the head code, not the block, so the block travels in the request
  descriptor the client already owns: the server writes it into the client's
  transfer buffer before replying, and the reply's code word is `chain[0]`.
  `PROC_IPC_SPAWN_WATCHED` is the only carrier
  (`wasmos_spawn_watch_desc_t.error_flags`/`error_chain`;
  [Process and IPC](09-process-and-ipc.md), "Watched Spawn"): the process
  manager wraps the kernel's `process`-domain failure under
  `proc_spawn.SPAWN_FAILED`. A reply without a descriptor carries the head
  alone.
- **Host calls are degenerate.** A host call is a direct trap, so transport is
  effectively always OK (or it traps/kills the process); a host call returns the
  scalar status (see the `xfer_buffer_read` example). The error object is an
  IPC-path construct, not a per-host-call one.

  Concrete sign convention for a **value-or-error** host call (one that returns a
  non-negative datum — an offset, id, or count — on success): return that value
  (`>= 0`) on success, or the packed domain code on failure. **Packed codes are
  negative**, like the transport axis: `WASMOS_ERR_MAKE(domain, code)` is the
  negative of `(domain << 16) | local_code`, so a code is returned, compared and
  decoded as-is — the sign both signals failure (`ret < 0`) and carries the
  reason, and no call site re-signs it: `-(int32_t)WASMOS_ERR_X` negates a
  negative code into a positive value, which a caller reads as success. A
  variable or parameter holding a packed code is `wasmos_error_code_t`
  (`int32_t`). A plain-status host call (no datum)
  returns `0` or the same code. Some older calls, among them the `ipc_*` and
  select-set family and `futex_wait`, still document a bare `-1`, which a guest
  decodes as `WASMOS_INVAL`.

  **The success value shares the channel with the error codes**, which bounds
  what a value-or-error host call may return: a datum with bit 31 set is read as
  a negative number, i.e. as an error. Any such call must therefore guarantee its
  success value stays below 2 GiB. `hostcall_value_check` states that rule for a
  value that should be small (an address from a bounded pool, an id, a size) and
  `hostcall_value_counter` for a monotonic counter, which has no small bound and
  is instead kept positive and wrapping at 2^31 so that differences across the
  wrap remain correct. A call whose datum genuinely uses the whole 32-bit range —
  a port read, a guest-chosen exit status — cannot be expressed on this channel at
  all and needs an out-parameter, the shape `io_region_in32` already has.

  **A domain holds only what is its own.** An error is attributed to the
  subsystem that owns the condition, never to a catch-all domain named after
  a layer (`hostcall`) or a caller. Where two subsystems would need the
  same condition, it belongs in the shared `kernel` domain rather than being
  spelled twice: that domain carries the facts the kernel establishes at the
  boundary (the caller cannot be resolved, the guest range is unmapped, the copy
  faulted, a capability check refused, a value does not fit) and the mapping
  failures every mapping call shares (unaligned, no window, paging failed). The
  counter-example in the tree is "denied", which many domains spell for
  themselves (`dma.DENY`, `net.DENIED`, `rtc.DENIED`, `irq.NOT_AUTHORIZED`,
  `io.NOT_AUTHORIZED`), and the reason a new authorization check at the host-call
  boundary goes to `kernel.NOT_AUTHORIZED`.

  `wasmos_frame_t` stores the pair in unsigned 16-bit fields (`domain`, `code`) —
  that is the wire encoding of a frame, and `WASMOS_ERR_MAKE` / `_DOMAIN_OF` /
  `_CODE_OF` are the only places the sign is applied or removed. Every accessor
  that yields a packed code (`wasmos_error_head` / `_root` / `_unwrap`) therefore
  returns the negative form, so `wasmos_error_head(e) == WASMOS_ERR_FS_NOT_FOUND`
  holds and `wasmos_strerror(rc)` takes a return value directly.
- **Language projection.** Every language gets the flat object (above). The
  generator adds a language-idiomatic projection for Zig only; a generated Rust
  `Result` nesting a domain error in a transport error is a proposal.
  A Zig error carries no value, so `wasmos_status.zig` also declares each
  domain's codes as an error set, `<Domain>Error` with one `<Domain><Code>`
  name per code (`FsError.FsNotFound`), with `<domain>ErrorFromCode` and
  `<domain>ErrorCode` converting between a name and its packed code;
  `DomainError` is the union of every set, with `domainErrorFromCode` and
  `domainErrorCode`, for a peer that relays codes of any domain (fs-manager
  passes a backend's code through). The libc bindings return a refused FS
  request's code in their own idiom: a negative Go `Error`, Rust
  `Error::Fs(code)`, the Zig `DomainError` name, and the AssemblyScript
  `fsLastError()` beside a null / false result. The generator refuses two codes
  whose Zig names collide.

### Wrapped and caused-by errors

The propagation policy's `caused_by` is a Go-style error chain, but Go's model —
a heap pointer chain built by `fmt.Errorf("…: %w", err)` and walked by
`errors.Unwrap`/`Is`/`As` — cannot cross a process boundary: errors travel as
IPC message data between isolated ring-3 address spaces, and the WASM apps are
no-heap/freestanding. A `caused_by` *pointer* is meaningless in the receiving
process. The chain is therefore represented as bounded, serializable value data,
and code generation supplies the Go ergonomics on top.

- **Chain, not a pointer graph.** A wrapped error is the fixed four-frame array
  of the result object; each frame is the `(domain, code, origin)` unit
  and "caused-by" is the next frame. `chain[0]` is the head (most abstracted);
  the first `domain == 0` terminates. On overflow beyond four frames the head and
  the root cause are retained and `WASMOS_ERR_FLAG_TRUNCATED` is set — the root
  cause is the most diagnostic and is never dropped.
- **Fixed cost where carried.** A reply that carries the chain carries it in full,
  in the reserved 32-byte block; unused frames are zero. A reply without a
  descriptor carries the head code alone.
- **Wrap = prepend; pass-through = forward.** To abstract a lower error a service
  puts its own `(domain, code)` frame at the head of the received chain and
  forwards; to re-raise it forwards the chain unchanged (provenance already lives
  in each frame's `origin`).

The generated helpers give the Go ergonomics without heap or pointers. In C they
are `static inline` functions over a caller-owned object:

```c
void   wasmos_error_init  (wasmos_error_t *e);              /* transport OK, empty chain  */
bool   wasmos_error_ok    (const wasmos_error_t *e);        /* transport OK, no head      */
void   wasmos_error_set   (wasmos_error_t *e, wasmos_error_domain_t dom,
                           uint16_t code, uint32_t origin); /* a chain of one frame       */
void   wasmos_error_wrap  (wasmos_error_t *e, wasmos_error_domain_t dom,
                           uint16_t code, uint32_t origin); /* push a new head            */
wasmos_error_code_t wasmos_error_head  (const wasmos_error_t *e);
wasmos_error_code_t wasmos_error_unwrap(const wasmos_error_t *e); /* the next frame's code */
wasmos_error_code_t wasmos_error_root  (const wasmos_error_t *e); /* the deepest frame's   */
bool   wasmos_error_is    (const wasmos_error_t *e, wasmos_error_code_t sentinel);
bool   wasmos_error_as    (const wasmos_error_t *e, wasmos_error_domain_t dom,
                           uint16_t *out_code);
size_t wasmos_strerror_chain   (const wasmos_error_t *e, char *buf, size_t n);
size_t wasmos_error_names_chain(const wasmos_error_t *e, char *buf, size_t n);
```

Because domains and codes come from the IDL, `wasmos_error_is`/`_as` match on
generated constants such as `WASMOS_ERR_FS_NOT_FOUND`. A single code decodes
through `wasmos_error_domain_name`, `wasmos_error_code_name` (`"fs.NOT_FOUND"`),
and `wasmos_strerror` (its description). `wasmos_strerror_chain` renders the
frames as `domain: description` joined by ` <- `; `wasmos_error_names_chain`
renders `domain.CODE` names instead, for a module whose data budget has no room
for the description table. Neither prints `origin`. Rust, Go, Zig, and
AssemblyScript have the same operations as methods or functions of their own
naming; the chain renderers exist in C, and the names form also in Zig
(`Error.renderNames`).

Free-form per-wrap strings are not carried over IPC (expensive in
no-heap/fixed-payload contexts). The `(domain, code)` identity is the message:
every code has a generated name, and its `abi/errors.yaml` `description` field
(defaulting to `domain.CODE`) is generated into the static table. Descriptions
are fixed, interned strings referenced by id — never a runtime-built string on
the wire.

### Enforcement of the no-bare-`-1` rule

`scripts/quality.sh` (`run_error_code_lint`) scans the C, Zig, and AssemblyScript
sources under `src/services` and `src/drivers` for `return -1;` and lists the
hits. The scan is advisory: it does not fail the run while the backlog exists.

## Rollout Plan

Implemented:

1. **Error vocabulary.** `abi/errors.yaml`, `wasmos_status_t`, the domain
   registry, per-language constants, and `wasmos_strerror`.
2. **Host-call generation.** `abi/hostcalls.yaml` and the generated kernel tables,
   AOT table, and language bindings.
3. **Opcode and value generation.** `abi/opcodes.yaml` and `abi/constants.yaml`,
   with the enums, the name lookup, and the reference tables.
4. **Packed-status adoption.** Services and host calls answer with packed codes.

Open:

- Fold `ipc_result_t` into `wasmos_status_t`, and give the calls and services that
  still return a bare `-1` a code; then make the `-1` scan a hard failure.
- Carry the cause chain on further replies that have a request descriptor.
- Generate pointer resolution and bounds checks from the parameter kinds.
- Extend `rpc:` beyond `rtc`, with a native flavor and callers.
- Assert an ABI version in every variant's translation unit.

## Guardrails

- The generators target only first-party emission sites, never `libs/warp`.
- Ring-3 is the assumed execution model, not a configuration choice: the WARP
  emission targets the ring-3 path (numbered `warp_ring3_dispatch`) only. There
  is no non-ring3 emission path, and none should be added.
- The generators live under `scripts/`; generated files are checked in with a
  `GENERATED` banner and verified by the `quality` target.
- Generation is an offline step, not a runtime dependency; the kernel and
  services consume only the emitted sources.

## Related

- [Runtime and Packaging](13-runtime-and-packaging.md) — host-call surface.
- [Drivers and Services](15-drivers-and-services.md) — IPC opcode allocation.
- [Capability and Policy](10-capability-and-policy.md) — error/status reporting.
- [Process and IPC](09-process-and-ipc.md) — reply status field and the
  futures the typed stubs build on.
