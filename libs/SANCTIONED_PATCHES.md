# Sanctioned patches to imported dependencies

Code under `libs/` that is imported via git subtree (`libs/warp` and every
other dependency) is never modified. The patches below are the only
exceptions. Anything outside them needs its own sanction, recorded here before
the change is made.

## WebAssembly threads-proposal atomics (WARP)

Upstream does not implement them. Sanctioned:

- decoding the `0xFE` atomic loads, stores and fence;
- in WARP's aarch64 backend, the alignment trap and the `DMB ISH` barriers that
  make them sequentially consistent — the `executeAtomicBarrierAfterLoad` /
  `executeAtomicBarrierBeforeStore` backend hooks, implemented by every WARP
  backend.

Extended by the user on 2026-12-26 to the read-modify-write forms, as a
prerequisite for guests that update shared ring headers
([Completion Ports](../docs/architecture/33-completion-ports.md)) and for C11
`<stdatomic.h>` and Rust `std` atomics in guests. Sanctioned:

- decoding the `0xFE` atomic read-modify-write opcodes:
  `atomic.rmw.add/sub/and/or/xor/xchg` and `atomic.rmw.cmpxchg`, in their
  i32, 8- and 16-bit and i64 forms, plus the i64 atomic loads and stores;
- the alignment trap and sequentially consistent ordering for every one of
  them, as for the loads and stores;
- the x86_64 backend emission (`lock xadd`, `xchg`, `lock cmpxchg`, and a
  `cmpxchg` loop for and/or/xor);
- the aarch64 backend emission as load-acquire-exclusive/store-release-exclusive
  loops (`ldaxr`/`stlxr`), which every supported core executes;
- TriCore keeps its refusal.

Extended again by the user on 2026-12-26 to the ARMv8.1 LSE fast path, with
the load/store-exclusive loops above kept as the baseline. Sanctioned:

- an aarch64 backend option that emits the LSE forms (`casal`, `ldaddal`,
  `swpal`, `ldclral`, `ldsetal`, `ldeoral` and their narrow variants) for the
  read-modify-write opcodes, chosen per compilation from the CPU features the
  caller passes in;
- recording, in WARP's AOT output, the CPU features the generated code
  requires, so a loader can refuse code the running CPU cannot execute.

## Saturating float-to-int conversions (WARP)

Sanctioned by the user on 2026-12-10. WebAssembly 2.0's `0xFC 0x00..0x07`
(`i32/i64.trunc_sat_f32/f64_s/u`), which WARP decoded but refused:

- the frontend lowering (`arithTypeOpcode` in `Common.hpp`);
- the x86_64 and AArch64 backend emission (`emitInstrsTruncSatFloatToInt`, the
  `saturating` path of AArch64's `emitInstrsTruncFloatToInt`);
- TriCore keeps its refusal.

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
  `GlobalDef` lives in raw compiler memory that is not constructed, so every
  field this binding adds must be set at every site that fills a `GlobalDef`
  (imported and defined globals alike); a field left unset surfaces
  as a `Global out of range` failure at compile time;
- the basedata padded to a 4 KiB multiple, so each instance's window onto the
  shared memory starts page-aligned, with the binary-module version carrying
  a WASMOS revision in its high half so binaries of another layout are
  refused; and an active memory manager that, for a shared memory, does not
  zero it and bounds every instance by the link set's size, which the
  embedder reports through a callback;
- in the x86_64 and AArch64 backends: `memory.size`/`memory.grow` through a
  memory-size cell shared by the link set, `call_indirect` and direct calls
  that switch to the target instance, and the trap path under such a switch.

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

## Shadow-stack bound of a link-set member (WARP)

Sanctioned by the user on 2026-12-27, for #1131 (part of #204): green-thread
coroutines give each activation a shadow-stack region of its own in every
module of a link set, all in the one shared linear memory
([Coroutines](../docs/architecture/32-coroutines-futures-promises.md), §52.3
and §52.8). Clang's prologue only subtracts from `__stack_pointer`, and WARP
bounds linear-memory accesses by the memory size only, so an activation whose
frames run below its region silently overwrites a neighbouring activation's
suspended frames. A protected guard page does not become a WARP trap, because
WASMOS builds WARP with active checks and no fault handler. Allowed:

- a basedata field, `Basedata::FromEnd::shadowStackLow`: per instance, the
  lowest value the instance's shadow-stack pointer may take, 0 for none; the
  runtime clears it at instantiation;
- the frontend marking, in a link-set member only, the imported mutable i32
  global `env.__stack_pointer` (the shadow-stack pointer of dylink.0, bound
  like every other imported global of a member), and emitting after every
  `global.set` of it a backend check that traps when the new value is below a
  non-zero `shadowStackLow`;
- the same marking and check, extended by the user on 2026-12-27, for the
  defined mutable i32 global a link-set member exports as `__stack_pointer`:
  the shadow-stack pointer of a fixed-layout main module (Rust, Zig, TinyGo,
  and C or C++ without `-pie`;
  [Dynamic Libraries](../docs/architecture/41-dynamic-libraries.md), "Memory
  Layout"), identified by the export section alone, which the frontend parses
  before the code section;
- that check in the x86_64 and AArch64 backends; TriCore, which builds no
  link-set member, refuses it;
- a new trap code, `TrapCode::SHADOW_STACK_OVERFLOW`, with its message;
- the binary-module version's WASMOS revision 6, so binaries of the previous
  basedata layout are refused.

The patch is two commits (subjects "warp: bound a link-set member's
shadow-stack pointer" and "warp: bound a link-set member's defined
shadow-stack pointer", `git log --oneline -- libs/warp`), each of which changes
`libs/warp` and this entry, nothing else. On a subtree update, reapply them by
cherry-picking both commits in that order, or by hand from the bullets above:
the field, the check and the revision change together.
