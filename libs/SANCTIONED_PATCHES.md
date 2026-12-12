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
