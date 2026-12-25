# Sanctioned patches to imported dependencies

Code under `libs/` that is imported via git subtree (`libs/wasm3`, `libs/warp`,
and every other dependency) is never modified. The patches below are the only
exceptions. Anything outside them needs its own sanction, recorded here before
the change is made.

## WebAssembly threads-proposal atomics (wasm3 + WARP)

Neither upstream implements them. Sanctioned:

- decoding the `0xFE` atomic loads, stores and fence in both runtimes;
- in WARP's aarch64 backend, the alignment trap and the `DMB ISH` barriers that
  make them sequentially consistent — the `executeAtomicBarrierAfterLoad` /
  `executeAtomicBarrierBeforeStore` backend hooks, implemented by every WARP
  backend.

## Saturating float-to-int conversions (WARP)

Sanctioned by the user on 2026-12-10. WebAssembly 2.0's `0xFC 0x00..0x07`
(`i32/i64.trunc_sat_f32/f64_s/u`), which WARP decoded but refused:

- the frontend lowering (`arithTypeOpcode` in `Common.hpp`);
- the x86_64 and AArch64 backend emission (`emitInstrsTruncSatFloatToInt`, the
  `saturating` path of AArch64's `emitInstrsTruncFloatToInt`);
- TriCore keeps its refusal.

wasm3 implements them upstream.

## Reserved-VA linear memory (wasm3)

wasm3 allocates linear memory with a relocating `m3_Realloc` block. WASMOS
backs it with a reserved-VA, non-relocating slot instead, so the base stays
pinned for the process lifetime and growth commits tail pages only
(docs/architecture/31-warp-ring3-implementation.md §15). Sanctioned, in
`libs/wasm3/source/m3_env.c` only:

- `ResizeMemory` reserving the slot on first use and growing it in place
  through `wasm3_linmem_reserve` / `wasm3_linmem_grow`
  (`src/kernel/wasm3/shim.c`) instead of reallocating (d7f644f02c);
- `InitMemory` setting `memory.maxPages` to 32768 (2 GiB, the slot size) for
  every module, whatever maximum the module declares (fbb5b0dc81).

The second edit departs from the WebAssembly spec: a module can grow past its
declared maximum. With no per-process memory limit, each wasm3 module can also
commit up to 2 GiB. Both consequences are tracked in #937.

## Dynamic linking of `dylink.0` modules (WARP)

Sanctioned by the user on 2026-12-20, for loadable shared libraries
([Dynamic Libraries](../docs/architecture/41-dynamic-libraries.md)). WARP
loads one instance per module of a link set, each precompiled, all sharing
one linear memory and one funcref table. Changes to WARP's frontend, runtime
and backends that this requires are allowed:

- the frontend accepting the imported memory, the imported funcref table and
  imported globals (mutable ones bound by value), immutable imported globals
  bound at instantiation instead of folded into code, and data and element
  segments placed at a `global.get` offset;
- function imports left unresolved in an AOT binary and bound at
  instantiation, and `call_indirect` signature checks against process-wide
  canonical signature ids;
- a runtime-owned, growable funcref table shared by the instances of a link
  set, an instantiation API that binds imports, globals, the table and the
  memory-size cell, and explicit start-function control;
- a compile option marking a module as a member of a link set: it keeps no
  global in a register, so every instance has one internal calling
  convention, and its `call_indirect` goes through the shared table whether
  it imports its table or defines it (a fixed-layout main module);
- the compiled binary recording, per exported function, the offset of its
  body, and the positions of the canonical signature map and of the
  memory-size record (the cell's address and the link set's maximum), under
  the binary version's WASMOS revision;
- for a link-set member, every imported global, the imported memory's page
  count and each global initialised from them bound at instantiation through
  a binding section of the compiled binary (`LinkSetBinding`), and its data
  and element segments recorded relative to one bound base, so one compiled
  binary (JIT or `warp_aot --link-set-member`) serves every load address;
  the binary records the member flag and both bases (WASMOS revision 4);
- the basedata padded to a 4 KiB multiple, so each instance's window onto the
  shared memory starts page-aligned, with the binary-module version carrying
  a WASMOS revision in its high half so binaries of another layout are
  refused; and an active memory manager that, for a shared memory, does not
  zero it and bounds every instance by the link set's size, which the
  embedder reports through a callback;
- in the x86_64 and AArch64 backends: `memory.size`/`memory.grow` through a
  memory-size cell shared by the link set, `call_indirect` and direct calls
  that switch to the target instance, and the trap path under such a switch.

wasm3 is not patched for this: it refuses a module that carries `dylink.0`.

## Start-function body offset (WARP)

Sanctioned by the user on 2026-12-25, for #841: the start function of a
library `dlopen` links must not run in ring 0. The kernel cannot run guest
code in ring 3 while it is inside the `dl_load` host call, so libc's `dlopen`
calls the start function itself, through a slot of the link set's funcref
table, as it calls the library's relocations and constructors
([Dynamic Libraries](../docs/architecture/41-dynamic-libraries.md),
"dlopen"). A table slot needs the function's body offset, which WARP records
for exported functions only. Allowed:

- `Frontend::serializeStartFunctionSection` writing, as the last u32 of the
  start-function section (`OPBVSF7`, inside the section size), the body
  offset of the start function, by the same rule as an export record's
  `OPBVEF10` (UINT32_MAX for a function without a body in the module);
- `BinaryModule::init` reading it into `startFunctionBodyOffset_`, with the
  getter `getStartFunctionBodyOffset`, and `WasmModule::getStartFunctionBodyOffset`
  returning it;
- the binary-module version's WASMOS revision 5, so binaries without the
  record are refused;
- the disassembler and `docs/implementation_details/BinaryLayout.md`
  describing `OPBVSF7`.

The patch is one commit (subject "warp: record the start function's body
offset", `git log --oneline -- libs/warp`) that changes `libs/warp` and adds
this entry, nothing else. On a subtree update, reapply its `libs/warp` part
by cherry-picking that commit, or by hand from the bullets above: the writer
and the reader of `OPBVSF7` change together with the revision.
