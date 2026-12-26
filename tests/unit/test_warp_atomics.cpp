/* Executes the WebAssembly threads-proposal atomics through the host-native
 * WARP JIT: every 0xFE load, store and read-modify-write opcode, their
 * alignment and bounds traps, and the read-modify-write forms under contention
 * from two threads.
 *
 * WARP is compiled for the build host's ISA (as for test_warp_wasm_coroutine),
 * so the code that runs is the kernel's compiler emitting for this machine: an
 * arm64 host runs the aarch64 backend's read-modify-writes on a weakly ordered
 * CPU, an x86_64 host the LOCK-prefixed forms. Every case runs once per aarch64
 * emission mode: the LDAXR/STLXR loops every core executes, and the ARMv8.1
 * LSE instructions (CASAL, LDADDAL, LDCLRAL, LDSETAL, LDEORAL, SWPAL) WARP
 * emits when the caller passes vb::CpuFeature::AARCH64_LSE. The LSE mode runs
 * only on a host CPU that implements FEAT_LSE (Apple silicon does) and is
 * skipped with a message elsewhere; the encoding cases check, without running
 * anything, that each mode emits its own instructions and records the CPU
 * features it requires. The modules are assembled here,
 * byte by byte, so each opcode is exercised with operands C cannot produce (a
 * narrow compare-exchange whose expected value has bits above the access size).
 *
 * Semantics checked (WebAssembly threads proposal): every read-modify-write
 * returns the old value zero-extended from the access size; compare-exchange
 * compares the loaded value with `expected` truncated to the access size and
 * stores `replacement` (truncated) only on a match; bytes beside the access are
 * untouched; an address that is not a multiple of the access size traps
 * (TrapCode::UNALIGNED_ATOMIC), and one past the end of linear memory traps
 * like a plain access. Each case returns 0 to pass or __LINE__ to fail
 * (test_shuffle.h). */
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__) && defined(__aarch64__)
#include <sys/auxv.h>
#endif

#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/BinaryModule.hpp"
#include "src/core/common/ILogger.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"
#include "src/core/common/VbExceptions.hpp"
#include "src/core/common/basedataoffsets.hpp"
#include "src/core/runtime/TrapException.hpp"

#include "test_shuffle.h"

namespace {

/* The lowest native stack address the JIT code may reach (WARP's stack fence):
 * 128 KiB below this frame, on the calling thread's own stack. */
uint8_t* stack_fence() {
    uint8_t marker = 0;
    return reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(&marker) -
                                      static_cast<uintptr_t>(128u * 1024u));
}

/* --- Module assembly ------------------------------------------------------ */

using Bytes = std::vector<uint8_t>;

void uleb(Bytes& out, uint64_t v) {
    do {
        uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
        v >>= 7;
        out.push_back(v != 0 ? static_cast<uint8_t>(b | 0x80u) : b);
    } while (v != 0);
}

void sleb(Bytes& out, int64_t v) {
    for (;;) {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        bool done = (v == 0 && (b & 0x40u) == 0) || (v == -1 && (b & 0x40u) != 0);
        out.push_back(done ? b : static_cast<uint8_t>(b | 0x80u));
        if (done) {
            return;
        }
    }
}

void section(Bytes& module, uint8_t id, const Bytes& body) {
    module.push_back(id);
    uleb(module, body.size());
    module.insert(module.end(), body.begin(), body.end());
}

enum : uint8_t {
    OP_BLOCK = 0x02,
    OP_LOOP = 0x03,
    OP_BR = 0x0C,
    OP_BR_IF = 0x0D,
    OP_END = 0x0B,
    OP_DROP = 0x1A,
    OP_LOCAL_GET = 0x20,
    OP_LOCAL_SET = 0x21,
    OP_I64_LOAD = 0x29,
    OP_I64_STORE = 0x37,
    OP_I32_CONST = 0x41,
    OP_I64_CONST = 0x42,
    OP_I32_EQZ = 0x45,
    OP_I32_GE_U = 0x4F,
    OP_I64_EQ = 0x51,
    OP_I64_GE_U = 0x5A,
    OP_I32_ADD = 0x6A,
    OP_I32_AND = 0x71,
    OP_I64_ADD = 0x7C,
    OP_I64_MUL = 0x7E,
    OP_I32_WRAP_I64 = 0xA7,
    OP_I64_EXTEND_I32_U = 0xAD,
    OP_ATOMIC = 0xFE,
    VOID_BLOCK = 0x40,
};

/* Atomic opcodes (the byte after 0xFE). */
constexpr uint8_t kFirstLoad = 0x10;
constexpr uint8_t kFirstStore = 0x17;
constexpr uint8_t kFirstRmw = 0x1E;
constexpr uint8_t kFirstCmpxchg = 0x48;
constexpr uint8_t kLast = 0x4E;

/* Seven forms per load, store and operation, in opcode order. */
constexpr uint32_t kFormSizeLog2[7] = {2, 3, 0, 1, 0, 1, 2};
constexpr bool kFormIs64[7] = {false, true, false, false, true, true, true};

uint32_t form_of(uint8_t op) {
    if (op < kFirstStore) {
        return op - kFirstLoad;
    }
    if (op < kFirstRmw) {
        return op - kFirstStore;
    }
    return (op - kFirstRmw) % 7u;
}

uint32_t size_log2(uint8_t op) {
    return kFormSizeLog2[form_of(op)];
}

bool is64(uint8_t op) {
    return kFormIs64[form_of(op)];
}

void atomic(Bytes& code, uint8_t op, uint32_t offset) {
    code.push_back(OP_ATOMIC);
    uleb(code, op);
    uleb(code, size_log2(op));
    uleb(code, offset);
}

/* Pushes local `index` (an i64) as the operand type of `op`. */
void operand(Bytes& code, uint8_t op, uint32_t index) {
    code.push_back(OP_LOCAL_GET);
    uleb(code, index);
    if (!is64(op)) {
        code.push_back(OP_I32_WRAP_I64);
    }
}

/* How an opcode function addresses memory. */
enum Variant : uint32_t {
    /* address in local 0, memarg offset 0 */
    V_DYNAMIC,
    /* address in local 0, memarg offset kOffset */
    V_OFFSET,
    /* i32.const kConstAddr, memarg offset 0 */
    V_CONST,
    /* address in local 0; three results of earlier atomics stay live across the
     * access and are added to its result */
    V_LIVE,
    V_COUNT,
};

constexpr uint32_t kOffset = 24;
constexpr uint32_t kConstAddr = 64;
/* The words V_LIVE's earlier atomics use. */
constexpr uint32_t kLiveLoad = 128;
constexpr uint32_t kLiveXchg = 136;
constexpr uint32_t kLiveCmpxchg = 144;

/* (i32 addr, i64 a, i64 b) -> i64: the opcode applied at addr, with `a` as the
 * stored or operand value (the expected value for cmpxchg) and `b` as the
 * replacement; the result is the opcode's result zero-extended, or 0 for a
 * store. */
Bytes opcode_body(uint8_t op, Variant v, uint32_t offset) {
    Bytes code;
    code.push_back(0); /* no locals */
    if (v == V_LIVE) {
        code.push_back(OP_I32_CONST);
        sleb(code, kLiveLoad);
        atomic(code, 0x11, 0); /* i64.atomic.load */
        code.push_back(OP_I32_CONST);
        sleb(code, kLiveXchg);
        code.push_back(OP_LOCAL_GET);
        uleb(code, 1);
        atomic(code, 0x42, 0); /* i64.atomic.rmw.xchg */
        code.push_back(OP_I32_CONST);
        sleb(code, kLiveCmpxchg);
        code.push_back(OP_LOCAL_GET);
        uleb(code, 2);
        code.push_back(OP_LOCAL_GET);
        uleb(code, 1);
        atomic(code, 0x49, 0); /* i64.atomic.rmw.cmpxchg */
    }
    if (v == V_CONST) {
        code.push_back(OP_I32_CONST);
        sleb(code, kConstAddr);
    } else {
        code.push_back(OP_LOCAL_GET);
        uleb(code, 0);
    }
    if (op < kFirstStore) {
        atomic(code, op, offset);
    } else if (op < kFirstRmw) {
        operand(code, op, 1);
        atomic(code, op, offset);
        code.push_back(OP_I64_CONST);
        sleb(code, 0);
    } else if (op < kFirstCmpxchg) {
        operand(code, op, 1);
        atomic(code, op, offset);
    } else {
        operand(code, op, 1);
        operand(code, op, 2);
        atomic(code, op, offset);
    }
    if (op >= kFirstRmw || op < kFirstStore) {
        if (!is64(op)) {
            code.push_back(OP_I64_EXTEND_I32_U);
        }
    }
    if (v == V_LIVE) {
        code.push_back(OP_I64_ADD);
        code.push_back(OP_I64_ADD);
        code.push_back(OP_I64_ADD);
    }
    code.push_back(OP_END);
    return code;
}

std::string export_name(uint8_t op, Variant v) {
    char name[16];
    std::snprintf(name, sizeof(name), "op%02x_%u", op, static_cast<unsigned>(v));
    return name;
}

/* --- Contention worker ---------------------------------------------------- */

/* Offsets from the worker's base address. */
constexpr uint32_t W_ADD64 = 0;      /* i64.atomic.rmw.add 1 */
constexpr uint32_t W_SUB32 = 8;      /* i32.atomic.rmw.sub 1 */
constexpr uint32_t W_ADD16 = 12;     /* i32.atomic.rmw16.add_u 1 */
constexpr uint32_t W_ADD8 = 14;      /* i32.atomic.rmw8.add_u 1 */
constexpr uint32_t W_ADD8_64 = 15;   /* i64.atomic.rmw8.add_u 1 */
constexpr uint32_t W_CAS64 = 16;     /* i64 load + cmpxchg retry loop, +1 */
constexpr uint32_t W_LOCK_XCHG = 24; /* i32 lock: xchg 1 to take, atomic store 0 to drop */
constexpr uint32_t W_LOCK_OR8 = 28;  /* 8-bit lock: or 1 to take, xor 1 to drop */
constexpr uint32_t W_LOCK_CAS16 =
    32;                              /* 16-bit lock: cmpxchg 0->1 to take, i64 and 0xFFFE to drop */
constexpr uint32_t W_ADD32_64 = 36;  /* i64.atomic.rmw32.add_u 3 */
constexpr uint32_t W_PLAIN_A = 64;   /* plain i64 counter under W_LOCK_XCHG */
constexpr uint32_t W_PLAIN_B = 72;   /* plain i64 counter under W_LOCK_OR8 */
constexpr uint32_t W_PLAIN_C = 80;   /* plain i64 counter under W_LOCK_CAS16 */
constexpr uint32_t W_CAS_TRIES = 88; /* i64.atomic.rmw.add 1 per W_CAS64 attempt */
constexpr uint32_t W_BARRIER = 96;   /* i64 round barrier: add 1, wait for 2 * (round + 1) */

void const_i32(Bytes& code, int64_t v) {
    code.push_back(OP_I32_CONST);
    sleb(code, v);
}

void const_i64(Bytes& code, int64_t v) {
    code.push_back(OP_I64_CONST);
    sleb(code, v);
}

void get(Bytes& code, uint32_t local) {
    code.push_back(OP_LOCAL_GET);
    uleb(code, local);
}

void set(Bytes& code, uint32_t local) {
    code.push_back(OP_LOCAL_SET);
    uleb(code, local);
}

/* `block loop <acquire> br_if 1 br 0 end end`: spins until `acquire` leaves a
 * nonzero i32. */
template <typename F> void spin_until(Bytes& code, F acquire) {
    code.push_back(OP_BLOCK);
    code.push_back(VOID_BLOCK);
    code.push_back(OP_LOOP);
    code.push_back(VOID_BLOCK);
    acquire();
    code.push_back(OP_BR_IF);
    uleb(code, 1);
    code.push_back(OP_BR);
    uleb(code, 0);
    code.push_back(OP_END);
    code.push_back(OP_END);
}

/* base + off holds a plain i64 that is incremented with a non-atomic load and
 * store: only the lock around it keeps two workers from losing updates. */
void plain_increment(Bytes& code, uint32_t off) {
    get(code, 0);
    get(code, 0);
    code.push_back(OP_I64_LOAD);
    uleb(code, 3);
    uleb(code, off);
    const_i64(code, 1);
    code.push_back(OP_I64_ADD);
    code.push_back(OP_I64_STORE);
    uleb(code, 3);
    uleb(code, off);
}

/* (i32 base, i32 n) -> i64: n rounds of every update at the W_* offsets. */
Bytes worker_body() {
    Bytes code;
    /* locals: 2 = i32 round, 3 = i64 old */
    code.push_back(2);
    code.push_back(1);
    code.push_back(0x7F);
    code.push_back(1);
    code.push_back(0x7E);

    code.push_back(OP_BLOCK);
    code.push_back(VOID_BLOCK);
    code.push_back(OP_LOOP);
    code.push_back(VOID_BLOCK);
    get(code, 2);
    get(code, 1);
    code.push_back(OP_I32_GE_U);
    code.push_back(OP_BR_IF);
    uleb(code, 1);

    /* Both workers run every round together: each arrives, then waits until
     * the other has arrived at the same round */
    get(code, 0);
    const_i64(code, 1);
    atomic(code, 0x1F, W_BARRIER); /* i64.atomic.rmw.add */
    code.push_back(OP_DROP);
    spin_until(code, [&] {
        get(code, 0);
        atomic(code, 0x11, W_BARRIER); /* i64.atomic.load */
        get(code, 2);
        code.push_back(OP_I64_EXTEND_I32_U);
        const_i64(code, 1);
        code.push_back(OP_I64_ADD);
        const_i64(code, 2);
        code.push_back(OP_I64_MUL);
        code.push_back(OP_I64_GE_U);
    });

    get(code, 0);
    const_i64(code, 1);
    atomic(code, 0x1F, W_ADD64); /* i64.atomic.rmw.add */
    code.push_back(OP_DROP);
    get(code, 0);
    const_i32(code, 1);
    atomic(code, 0x25, W_SUB32); /* i32.atomic.rmw.sub */
    code.push_back(OP_DROP);
    get(code, 0);
    const_i32(code, 1);
    atomic(code, 0x21, W_ADD16); /* i32.atomic.rmw16.add_u */
    code.push_back(OP_DROP);
    get(code, 0);
    const_i32(code, 1);
    atomic(code, 0x20, W_ADD8); /* i32.atomic.rmw8.add_u */
    code.push_back(OP_DROP);
    get(code, 0);
    const_i64(code, 1);
    atomic(code, 0x22, W_ADD8_64); /* i64.atomic.rmw8.add_u */
    code.push_back(OP_DROP);
    get(code, 0);
    const_i64(code, 3);
    atomic(code, 0x24, W_ADD32_64); /* i64.atomic.rmw32.add_u */
    code.push_back(OP_DROP);

    /* old = load; until cmpxchg(old, old + 1) returns old */
    spin_until(code, [&] {
        get(code, 0);
        const_i64(code, 1);
        atomic(code, 0x1F, W_CAS_TRIES); /* i64.atomic.rmw.add */
        code.push_back(OP_DROP);
        get(code, 0);
        atomic(code, 0x11, W_CAS64); /* i64.atomic.load */
        set(code, 3);
        get(code, 0);
        get(code, 3);
        get(code, 3);
        const_i64(code, 1);
        code.push_back(OP_I64_ADD);
        atomic(code, 0x49, W_CAS64); /* i64.atomic.rmw.cmpxchg */
        get(code, 3);
        code.push_back(OP_I64_EQ);
    });

    /* lock A: xchg(1) == 0 takes it */
    spin_until(code, [&] {
        get(code, 0);
        const_i32(code, 1);
        atomic(code, 0x41, W_LOCK_XCHG); /* i32.atomic.rmw.xchg */
        code.push_back(OP_I32_EQZ);
    });
    plain_increment(code, W_PLAIN_A);
    get(code, 0);
    const_i32(code, 0);
    atomic(code, 0x17, W_LOCK_XCHG); /* i32.atomic.store */

    /* lock B: (or8(1) & 1) == 0 takes it, xor8(1) drops it */
    spin_until(code, [&] {
        get(code, 0);
        const_i32(code, 1);
        atomic(code, 0x35, W_LOCK_OR8); /* i32.atomic.rmw8.or_u */
        const_i32(code, 1);
        code.push_back(OP_I32_AND);
        code.push_back(OP_I32_EQZ);
    });
    plain_increment(code, W_PLAIN_B);
    get(code, 0);
    const_i32(code, 1);
    atomic(code, 0x3C, W_LOCK_OR8); /* i32.atomic.rmw8.xor_u */
    code.push_back(OP_DROP);

    /* lock C: cmpxchg16(0, 1) == 0 takes it, and16(0xFFFE) drops it */
    spin_until(code, [&] {
        get(code, 0);
        const_i32(code, 0);
        const_i32(code, 1);
        atomic(code, 0x4B, W_LOCK_CAS16); /* i32.atomic.rmw16.cmpxchg_u */
        code.push_back(OP_I32_EQZ);
    });
    plain_increment(code, W_PLAIN_C);
    get(code, 0);
    const_i64(code, 0xFFFE);
    atomic(code, 0x31, W_LOCK_CAS16); /* i64.atomic.rmw16.and_u */
    code.push_back(OP_DROP);

    get(code, 2);
    const_i32(code, 1);
    code.push_back(OP_I32_ADD);
    set(code, 2);
    code.push_back(OP_BR);
    uleb(code, 0);
    code.push_back(OP_END);
    code.push_back(OP_END);

    const_i64(code, 0);
    code.push_back(OP_END);
    return code;
}

using Functions = std::vector<std::pair<std::string, Bytes>>;

/* A module of `fns`, the first `opcode_fns` of type 0 and the rest of type 1,
 * each exported under its name, and one memory of exactly `pages` 64 KiB
 * pages (no growth). */
Bytes assemble(const Functions& fns, uint32_t opcode_fns, uint32_t pages) {
    Bytes module = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    /* type 0: (i32 i64 i64) -> i64; type 1: (i32 i32) -> i64 */
    section(module, 1, {2, 0x60, 3, 0x7F, 0x7E, 0x7E, 1, 0x7E, 0x60, 2, 0x7F, 0x7F, 1, 0x7E});
    Bytes funcs;
    uleb(funcs, fns.size());
    for (uint32_t i = 0; i < fns.size(); ++i) {
        funcs.push_back(i < opcode_fns ? 0 : 1);
    }
    section(module, 3, funcs);
    Bytes memory = {1, 0x01};
    uleb(memory, pages);
    uleb(memory, pages);
    section(module, 5, memory);
    Bytes exports;
    uleb(exports, fns.size());
    for (uint32_t i = 0; i < fns.size(); ++i) {
        uleb(exports, fns[i].first.size());
        exports.insert(exports.end(), fns[i].first.begin(), fns[i].first.end());
        exports.push_back(0x00);
        uleb(exports, i);
    }
    section(module, 7, exports);
    Bytes code;
    uleb(code, fns.size());
    for (const auto& f : fns) {
        uleb(code, f.second.size());
        code.insert(code.end(), f.second.begin(), f.second.end());
    }
    section(module, 10, code);
    return module;
}

/* One memory of exactly one page (64 KiB, no growth), every opcode function in
 * every variant, and "worker". */
Bytes build_module() {
    Functions fns;
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        for (uint32_t v = 0; v < V_COUNT; ++v) {
            fns.emplace_back(export_name(static_cast<uint8_t>(op), static_cast<Variant>(v)),
                             opcode_body(static_cast<uint8_t>(op),
                                         static_cast<Variant>(v),
                                         v == V_OFFSET ? kOffset : 0u));
        }
    }
    const uint32_t opcode_fns = static_cast<uint32_t>(fns.size());
    fns.emplace_back("worker", worker_body());
    return assemble(fns, opcode_fns, 1u);
}

/* Large memarg offsets, each taking another address computation path:
 * above 4095 an aarch64 ADD immediate needs its shifted form, above 0xFFFFFF
 * aarch64 adds through a temporary register, and above INT32_MAX x86_64 adds
 * through the spill region. The effective address is address + offset
 * computed in 33 bits (WebAssembly core, "Memory Instructions"): a sum that a
 * 32-bit add would wrap to a small address is out of bounds. */
constexpr uint32_t kLargeOffsets[] = {0x1238u, 0x1000008u, 0x80000010u};
/* The largest offset that stays inside the large-offset module's memory. */
constexpr uint32_t kLargeInBounds = 0x1000008u;
constexpr uint32_t kLargePages = 260u; /* 0x1040000 bytes */

std::string large_name(uint8_t op, uint32_t offset) {
    char name[24];
    std::snprintf(name, sizeof(name), "op%02x_off%x", op, offset);
    return name;
}

/* Every opcode function with each of kLargeOffsets, over kLargePages pages. */
Bytes build_large_offset_module() {
    Functions fns;
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        for (uint32_t offset : kLargeOffsets) {
            fns.emplace_back(large_name(static_cast<uint8_t>(op), offset),
                             opcode_body(static_cast<uint8_t>(op), V_DYNAMIC, offset));
        }
    }
    return assemble(fns, static_cast<uint32_t>(fns.size()), kLargePages);
}

/* --- Reference semantics -------------------------------------------------- */

uint64_t width_mask(uint32_t log2) {
    return log2 == 3u ? ~0ull : ((1ull << (8u << log2)) - 1u);
}

uint64_t mem_read(const uint8_t* mem, uint32_t addr, uint32_t log2) {
    uint64_t v = 0;
    std::memcpy(&v, mem + addr, 1u << log2); /* little-endian hosts */
    return v;
}

void mem_write(uint8_t* mem, uint32_t addr, uint32_t log2, uint64_t v) {
    std::memcpy(mem + addr, &v, 1u << log2);
}

/* Applies `op` to `mem` as the threads proposal defines it and answers the
 * function's result (the old value, zero-extended; 0 for a store). `a` and `b`
 * are the function's i64 arguments; an i32 form sees them wrapped. */
uint64_t reference(uint8_t op, uint8_t* mem, uint32_t addr, uint64_t a, uint64_t b) {
    uint32_t log2 = size_log2(op);
    uint64_t mask = width_mask(log2);
    if (!is64(op)) {
        a &= 0xFFFFFFFFull;
        b &= 0xFFFFFFFFull;
    }
    uint64_t old = mem_read(mem, addr, log2);
    if (op < kFirstStore) {
        return old;
    }
    if (op < kFirstRmw) {
        mem_write(mem, addr, log2, a & mask);
        return 0;
    }
    if (op >= kFirstCmpxchg) {
        if (old == (a & mask)) {
            mem_write(mem, addr, log2, b & mask);
        }
        return old;
    }
    uint64_t next = 0;
    switch ((op - kFirstRmw) / 7u) {
    case 0:
        next = old + a;
        break;
    case 1:
        next = old - a;
        break;
    case 2:
        next = old & a;
        break;
    case 3:
        next = old | a;
        break;
    case 4:
        next = old ^ a;
        break;
    default:
        next = a;
        break;
    }
    mem_write(mem, addr, log2, next & mask);
    return old;
}

/* --- Module instance ------------------------------------------------------ */

vb::ILogger g_logger;
Bytes g_bytes;
Bytes g_large_offset_bytes;
/* The CPU features every module of the running case is compiled for
 * (WasmModule::setCpuFeatures): 0 for the LDAXR/STLXR loops,
 * vb::CpuFeature::AARCH64_LSE for the LSE instructions. */
uint32_t g_cpu_features = 0u;

struct Instance {
    std::unique_ptr<vb::WasmModule> wasm;
    uint8_t* mem = nullptr;
};

/* `pressure` compiles with WARP's simulated high register pressure, which
 * spills where the normal allocator keeps values in registers. `mem` points
 * at wasm address `region`, of which `region_len` bytes are accessible. */
bool instantiate(Instance& inst, bool pressure, const Bytes& bytes = g_bytes, uint32_t region = 0u,
                 uint32_t region_len = 65536u) {
    inst.wasm.reset(new vb::WasmModule(g_logger));
    inst.wasm->setCpuFeatures(g_cpu_features);
    vb::WasmModule::CompileResult compiled =
        inst.wasm->compile(vb::Span<uint8_t const>(bytes.data(), bytes.size()),
                           vb::Span<vb::NativeSymbol const>(),
                           pressure);
    inst.wasm->initFromCompiledBinary(compiled.getModule().span(),
                                      vb::Span<vb::NativeSymbol const>(),
                                      compiled.getDebugSymbol().span());
    inst.wasm->start(stack_fence());
    inst.mem = inst.wasm->getLinearMemoryRegion(region, region_len);
    return inst.mem != nullptr;
}

uint64_t call(Instance& inst, uint8_t op, Variant v, uint32_t addr, uint64_t a, uint64_t b) {
    std::string name = export_name(op, v);
    auto r = inst.wasm->callExportedFunctionWithName<1>(stack_fence(), name.c_str(), addr, a, b);
    return r[0].i64;
}

/* Fills the test area with a pattern every byte of which differs. */
void fill(uint8_t* mem) {
    for (uint32_t i = 0; i < 512u; ++i) {
        mem[i] = static_cast<uint8_t>(0x5Au + i * 37u);
    }
}

constexpr uint32_t kBase = 256;

/* Operand values: high bits set in every byte, so a wrong width or a missing
 * truncation shows. */
constexpr uint64_t kValues[] = {
    0x0000000000000001ull,
    0xFFFFFFFFFFFFFFFFull,
    0x8123456789ABCDEFull,
    0x00000000FFFFFF80ull,
    0x7FFF00FF00FF8001ull,
};

/* --- Cases ---------------------------------------------------------------- */

/* Every opcode, at every naturally aligned position of a 16-byte window, for
 * each operand value: the result and all 16 bytes match the reference. */
int check_every_opcode_matches_the_reference(bool pressure) {
    Instance inst;
    if (!instantiate(inst, pressure)) {
        return __LINE__;
    }
    uint8_t want[512];
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        uint32_t log2 = size_log2(static_cast<uint8_t>(op));
        for (uint32_t pos = 0; pos < 16u; pos += 1u << log2) {
            for (uint64_t a : kValues) {
                for (uint64_t b : kValues) {
                    for (uint32_t v = V_DYNAMIC; v <= V_OFFSET; ++v) {
                        fill(inst.mem);
                        std::memcpy(want, inst.mem, 512u);
                        uint32_t addr = kBase + pos;
                        uint64_t expect = reference(static_cast<uint8_t>(op), want, addr, a, b);
                        uint32_t arg = (v == V_OFFSET) ? addr - kOffset : addr;
                        uint64_t got = call(
                            inst, static_cast<uint8_t>(op), static_cast<Variant>(v), arg, a, b);
                        if (got != expect || std::memcmp(want, inst.mem, 512u) != 0) {
                            std::fprintf(
                                stderr,
                                "op 0xfe %02x variant %u at %u a=%016llx b=%016llx: got %016llx "
                                "want %016llx%s\n",
                                op,
                                v,
                                addr,
                                static_cast<unsigned long long>(a),
                                static_cast<unsigned long long>(b),
                                static_cast<unsigned long long>(got),
                                static_cast<unsigned long long>(expect),
                                std::memcmp(want, inst.mem, 512u) != 0 ? " (memory differs)" : "");
                            return __LINE__;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

int test_every_opcode_matches_the_reference() {
    int rc = check_every_opcode_matches_the_reference(false);
    return rc != 0 ? rc : check_every_opcode_matches_the_reference(true);
}

/* A compare-exchange that matches: expected is the current value with bits
 * above the access size set, which must not take part in the comparison. */
int check_cmpxchg_compares_the_truncated_expected_value(bool pressure) {
    Instance inst;
    if (!instantiate(inst, pressure)) {
        return __LINE__;
    }
    for (uint32_t op = kFirstCmpxchg; op <= kLast; ++op) {
        uint32_t log2 = size_log2(static_cast<uint8_t>(op));
        if (log2 == 3u) {
            continue;
        }
        fill(inst.mem);
        uint64_t cur = mem_read(inst.mem, kBase, log2);
        uint64_t expected = cur | (~width_mask(log2) & 0xA5A5A5A5A5A5A5A5ull);
        uint64_t repl = 0x1122334455667788ull;
        uint64_t got = call(inst, static_cast<uint8_t>(op), V_DYNAMIC, kBase, expected, repl);
        if (got != cur || mem_read(inst.mem, kBase, log2) != (repl & width_mask(log2))) {
            std::fprintf(stderr,
                         "op 0xfe %02x: got %llx, stored %llx\n",
                         op,
                         static_cast<unsigned long long>(got),
                         static_cast<unsigned long long>(mem_read(inst.mem, kBase, log2)));
            return __LINE__;
        }
    }
    return 0;
}

int test_cmpxchg_compares_the_truncated_expected_value() {
    int rc = check_cmpxchg_compares_the_truncated_expected_value(false);
    return rc != 0 ? rc : check_cmpxchg_compares_the_truncated_expected_value(true);
}

/* The constant-address form and the form with three earlier atomic results
 * live across the access (which on x86_64 must move one out of RAX first). */
int check_constant_address_and_live_values(bool pressure) {
    Instance inst;
    if (!instantiate(inst, pressure)) {
        return __LINE__;
    }
    uint8_t want[512];
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        for (uint64_t a : kValues) {
            fill(inst.mem);
            std::memcpy(want, inst.mem, 512u);
            uint64_t expect = reference(static_cast<uint8_t>(op), want, kConstAddr, a, kValues[2]);
            uint64_t got = call(inst, static_cast<uint8_t>(op), V_CONST, 0u, a, kValues[2]);
            if (got != expect || std::memcmp(want, inst.mem, 512u) != 0) {
                std::fprintf(stderr,
                             "op 0xfe %02x constant address: got %llx want %llx\n",
                             op,
                             static_cast<unsigned long long>(got),
                             static_cast<unsigned long long>(expect));
                return __LINE__;
            }

            fill(inst.mem);
            std::memcpy(want, inst.mem, 512u);
            uint64_t b = kValues[4];
            uint64_t live = mem_read(want, kLiveLoad, 3);
            live += reference(0x42, want, kLiveXchg, a, 0);
            live += reference(0x49, want, kLiveCmpxchg, b, a);
            expect = live + reference(static_cast<uint8_t>(op), want, kBase, a, b);
            got = call(inst, static_cast<uint8_t>(op), V_LIVE, kBase, a, b);
            if (got != expect || std::memcmp(want, inst.mem, 512u) != 0) {
                std::fprintf(stderr,
                             "op 0xfe %02x with live values: got %llx want %llx\n",
                             op,
                             static_cast<unsigned long long>(got),
                             static_cast<unsigned long long>(expect));
                return __LINE__;
            }
        }
    }
    return 0;
}

int test_constant_address_and_live_values() {
    int rc = check_constant_address_and_live_values(false);
    return rc != 0 ? rc : check_constant_address_and_live_values(true);
}

uint32_t trap_code(Instance& inst, uint8_t op, Variant v, uint32_t addr) {
    try {
        static_cast<void>(call(inst, op, v, addr, 1u, 2u));
    } catch (const vb::TrapException& trap) {
        return static_cast<uint32_t>(trap.getTrapCode());
    }
    return UINT32_MAX;
}

/* A misaligned effective address traps before memory is touched, with the
 * offset taking part in the alignment; so does one past the end of memory. The
 * last aligned access inside memory does not trap. */
int check_misaligned_and_out_of_bounds_accesses_trap(bool pressure) {
    Instance inst;
    if (!instantiate(inst, pressure)) {
        return __LINE__;
    }
    uint8_t before[512];
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        uint32_t size = 1u << size_log2(static_cast<uint8_t>(op));
        fill(inst.mem);
        std::memcpy(before, inst.mem, 512u);
        if (size > 1u) {
            for (uint32_t mis = 1; mis < size; ++mis) {
                if (trap_code(inst, static_cast<uint8_t>(op), V_DYNAMIC, kBase + mis) !=
                        static_cast<uint32_t>(vb::TrapCode::UNALIGNED_ATOMIC) ||
                    trap_code(inst, static_cast<uint8_t>(op), V_OFFSET, kBase - kOffset + mis) !=
                        static_cast<uint32_t>(vb::TrapCode::UNALIGNED_ATOMIC)) {
                    std::fprintf(stderr, "op 0xfe %02x: no alignment trap at +%u\n", op, mis);
                    return __LINE__;
                }
            }
            if (std::memcmp(before, inst.mem, 512u) != 0) {
                return __LINE__;
            }
        }
        if (trap_code(inst, static_cast<uint8_t>(op), V_DYNAMIC, 65536u) !=
            static_cast<uint32_t>(vb::TrapCode::LINMEM_OUTOFBOUNDSACCESS)) {
            std::fprintf(stderr, "op 0xfe %02x: no bounds trap\n", op);
            return __LINE__;
        }
        if (trap_code(inst, static_cast<uint8_t>(op), V_DYNAMIC, 65536u - size) != UINT32_MAX) {
            std::fprintf(stderr, "op 0xfe %02x: the last word of memory trapped\n", op);
            return __LINE__;
        }
    }
    return 0;
}

int test_misaligned_and_out_of_bounds_accesses_trap() {
    int rc = check_misaligned_and_out_of_bounds_accesses_trap(false);
    return rc != 0 ? rc : check_misaligned_and_out_of_bounds_accesses_trap(true);
}

/* i32.atomic.rmw.add at address 0 with alignment immediate `align`, in a
 * function () -> i32. */
Bytes alignment_module(uint8_t align) {
    Bytes module = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    section(module, 1, {1, 0x60, 0, 1, 0x7F});
    section(module, 3, {1, 0});
    section(module, 5, {1, 0x01, 1, 1});
    section(module,
            10,
            {1, 10, 0, OP_I32_CONST, 0, OP_I32_CONST, 1, OP_ATOMIC, 0x1E, align, 0, OP_END});
    return module;
}

/* The message of the vb::ValidationException compiling `module` throws, or
 * nullptr when it compiles. */
const char* validation_error(const Bytes& module) {
    try {
        vb::WasmModule wasm(g_logger);
        wasm.setCpuFeatures(g_cpu_features);
        wasm.initFromBytecode(vb::Span<uint8_t const>(module.data(), module.size()),
                              vb::Span<vb::NativeSymbol const>(),
                              false);
    } catch (const vb::ValidationException& error) {
        return error.what();
    }
    return nullptr;
}

/* An atomic memarg must name exactly the natural alignment (threads proposal,
 * validation): i32.atomic.rmw.add with alignment 1 or 3 is refused as
 * Alignment_out_of_range, and the same instruction with alignment 2 compiles. */
int test_wrong_alignment_immediate_is_rejected() {
    for (uint8_t align : {static_cast<uint8_t>(1u), static_cast<uint8_t>(3u)}) {
        const char* error = validation_error(alignment_module(align));
        if (error == nullptr || std::strcmp(error, "Alignment out of range") != 0) {
            std::fprintf(stderr,
                         "alignment %u: %s\n",
                         static_cast<unsigned>(align),
                         error != nullptr ? error : "compiled");
            return __LINE__;
        }
    }
    const char* natural = validation_error(alignment_module(2u));
    if (natural != nullptr) {
        std::fprintf(stderr, "natural alignment refused: %s\n", natural);
        return __LINE__;
    }
    return 0;
}

/* Every opcode with each large offset: where address + offset is inside
 * memory the result and the bytes around the access match the reference;
 * where a 32-bit add would wrap address + offset to 16 (an aligned address
 * inside memory) the access traps and memory is untouched. WARP's bounds
 * check reports an effective address at or above 2^32 as
 * LINMEM_COULDNOTEXTEND (Runtime::handleExtensionRequest refuses any length
 * past UINT32_MAX) rather than LINMEM_OUTOFBOUNDSACCESS; either is the trap. */
int check_large_offsets(bool pressure) {
    constexpr uint32_t kWindow = 512u;
    constexpr uint32_t kTarget = kLargeInBounds + 256u; /* 8-byte aligned */
    constexpr uint32_t kWrapped = 16u;
    Instance inst;
    if (!instantiate(inst, pressure, g_large_offset_bytes, 0u, kLargePages * 65536u)) {
        return __LINE__;
    }
    uint8_t* window = inst.mem + kTarget - 256u;
    uint8_t want[kWindow];
    uint8_t low[kWindow];
    for (uint32_t op = kFirstLoad; op <= kLast; ++op) {
        for (uint32_t offset : kLargeOffsets) {
            std::string name = large_name(static_cast<uint8_t>(op), offset);
            if (offset <= kLargeInBounds) {
                for (uint64_t a : kValues) {
                    fill(window);
                    std::memcpy(want, window, kWindow);
                    uint64_t expect =
                        reference(static_cast<uint8_t>(op), want, 256u, a, kValues[2]);
                    auto r = inst.wasm->callExportedFunctionWithName<1>(
                        stack_fence(), name.c_str(), kTarget - offset, a, kValues[2]);
                    if (r[0].i64 != expect || std::memcmp(want, window, kWindow) != 0) {
                        std::fprintf(stderr,
                                     "op 0xfe %02x offset 0x%x: got %016llx want %016llx%s\n",
                                     op,
                                     offset,
                                     static_cast<unsigned long long>(r[0].i64),
                                     static_cast<unsigned long long>(expect),
                                     std::memcmp(want, window, kWindow) != 0 ? " (memory differs)"
                                                                             : "");
                        return __LINE__;
                    }
                }
            }
            fill(inst.mem);
            std::memcpy(low, inst.mem, kWindow);
            uint32_t addr = static_cast<uint32_t>((1ull << 32) - offset + kWrapped);
            uint32_t trap = UINT32_MAX;
            try {
                static_cast<void>(inst.wasm->callExportedFunctionWithName<1>(
                    stack_fence(), name.c_str(), addr, kValues[0], kValues[1]));
            } catch (const vb::TrapException& error) {
                trap = static_cast<uint32_t>(error.getTrapCode());
            }
            if ((trap != static_cast<uint32_t>(vb::TrapCode::LINMEM_OUTOFBOUNDSACCESS) &&
                 trap != static_cast<uint32_t>(vb::TrapCode::LINMEM_COULDNOTEXTEND)) ||
                std::memcmp(low, inst.mem, kWindow) != 0) {
                std::fprintf(stderr,
                             "op 0xfe %02x: address 0x%x + offset 0x%x did not trap (trap %u)\n",
                             op,
                             addr,
                             offset,
                             trap);
                return __LINE__;
            }
        }
    }
    return 0;
}

int test_large_offsets_and_wrapping_addresses() {
    int rc = check_large_offsets(false);
    return rc != 0 ? rc : check_large_offsets(true);
}

/* --- Two instances over one memory ---------------------------------------- */

/* WARP's job memory is the instance's basedata followed by its linear memory.
 * Each instance gets a window: private pages for the basedata, then one shared
 * memory object at the first host page boundary after it, so a wasm address
 * means the same byte in both instances (as in test_warp_dylink). The next job
 * memory WARP allocates after `g_pending` is armed gets the window. */

struct Window {
    uint8_t* reserve = nullptr;
    size_t reserve_len = 0;
    uint8_t* job = nullptr;
    size_t cap = 0;
};

Window g_windows[2];
Window* g_pending = nullptr;

void* hook_realloc(void* ptr, size_t size) {
    for (const Window& w : g_windows) {
        if (w.job != nullptr && ptr == w.job) {
            return size <= w.cap ? ptr : nullptr;
        }
    }
    if (ptr == nullptr && g_pending != nullptr) {
        Window* w = g_pending;
        g_pending = nullptr;
        return size <= w->cap ? w->job : nullptr;
    }
    return std::realloc(ptr, size);
}

void hook_free(void* ptr) {
    for (const Window& w : g_windows) {
        if (w.job != nullptr && ptr == w.job) {
            return;
        }
    }
    std::free(ptr);
}

/* The shared memory's size in wasm pages (WasmModule::setSharedLinearMemory). */
uint32_t one_page(void* ctx) {
    static_cast<void>(ctx);
    return 1u;
}

bool window_map(int fd, size_t size, uint32_t basedata, Window& out) {
    size_t page = static_cast<size_t>(getpagesize());
    size_t head = (basedata + page - 1u) & ~(page - 1u);
    out.reserve_len = head + size;
    void* r = mmap(nullptr, out.reserve_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (r == MAP_FAILED) {
        return false;
    }
    out.reserve = static_cast<uint8_t*>(r);
    uint8_t* linmem = out.reserve + head;
    if (mmap(linmem, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        munmap(out.reserve, out.reserve_len);
        out.reserve = nullptr;
        return false;
    }
    out.job = linmem - basedata;
    out.cap = basedata + size;
    return true;
}

/* Two threads, each in its own instance, run every update of "worker" n times
 * on the same 104 bytes, round by round together (W_BARRIER). Each
 * read-modify-write is atomic, so no update is lost: every counter ends at
 * exactly twice its per-worker total (wrapped to its width) and every lock is
 * free. The plain counters prove the locks built from xchg, or/xor and
 * cmpxchg/and order the plain accesses between them (acquire on taking,
 * release on dropping). A lost update can also leave a lock taken or the
 * barrier short, which hangs the workers until the case's watchdog fires.
 * Needs two CPUs: the barrier spins, so on one the rounds would wait out
 * scheduler slices. */
int test_two_threads_lose_no_update() {
    if (std::thread::hardware_concurrency() < 2u) {
        std::fprintf(stderr, "test_warp_atomics: one CPU, no contention to test\n");
        return 0;
    }
    constexpr uint32_t kRounds = 200000;
    constexpr uint32_t kWorkBase = 1024;
    constexpr size_t kMemBytes = 65536;
    char name[64];
    std::snprintf(name, sizeof(name), "/wasmos-atomics-%d", static_cast<int>(getpid()));
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return __LINE__;
    }
    shm_unlink(name);
    if (ftruncate(fd, static_cast<off_t>(kMemBytes)) != 0) {
        close(fd);
        return __LINE__;
    }

    int rc = 0;
    Instance inst[2];
    {
        vb::WasmModule compiler(g_logger);
        compiler.setCpuFeatures(g_cpu_features);
        vb::WasmModule::CompileResult compiled =
            compiler.compile(vb::Span<uint8_t const>(g_bytes.data(), g_bytes.size()),
                             vb::Span<vb::NativeSymbol const>(),
                             false);
        vb::BinaryModule binary;
        binary.init(compiled.getModule().span());
        uint32_t basedata =
            Basedata::length(binary.getLinkDataLength(), binary.getStacktraceEntryCount());
        for (uint32_t i = 0; i < 2u && rc == 0; ++i) {
            if (!window_map(fd, kMemBytes, basedata, g_windows[i])) {
                rc = __LINE__;
                break;
            }
            g_pending = &g_windows[i];
            inst[i].wasm.reset(new vb::WasmModule(g_logger));
            /* Neither instance zero-fills the memory the other already uses */
            inst[i].wasm->setSharedLinearMemory(one_page, nullptr);
            inst[i].wasm->initFromCompiledBinary(compiled.getModule().span(),
                                                 vb::Span<vb::NativeSymbol const>(),
                                                 compiled.getDebugSymbol().span());
            inst[i].wasm->start(stack_fence());
            /* The whole page is usable before either worker runs */
            inst[i].mem = inst[i].wasm->getLinearMemoryRegion(0u, static_cast<uint32_t>(kMemBytes));
            if (g_pending != nullptr || inst[i].mem != g_windows[i].job + basedata) {
                rc = __LINE__;
            }
        }
    }
    if (rc == 0) {
        std::memset(inst[0].mem + kWorkBase, 0, 128u);
        inst[1].mem[kWorkBase + 100u] = 0x77u;
        if (inst[0].mem[kWorkBase + 100u] != 0x77u) {
            rc = __LINE__; /* the two instances do not share their memory */
        }
        inst[1].mem[kWorkBase + 100u] = 0u;
    }
    if (rc == 0) {
        std::exception_ptr errors[2];
        /* Both threads enter "worker" together, so their rounds overlap */
        std::atomic<uint32_t> arrived{0};
        auto run = [&](uint32_t i) {
            arrived.fetch_add(1u);
            while (arrived.load() < 2u) {
            }
            try {
                static_cast<void>(inst[i].wasm->callExportedFunctionWithName<1>(
                    stack_fence(), "worker", kWorkBase, kRounds));
            } catch (...) {
                errors[i] = std::current_exception();
            }
        };
        std::thread t0(run, 0u);
        std::thread t1(run, 1u);
        t0.join();
        t1.join();
        for (const std::exception_ptr& e : errors) {
            if (e) {
                std::rethrow_exception(e);
            }
        }
        const uint8_t* m = inst[0].mem + kWorkBase;
        const uint64_t total = 2ull * kRounds;
        struct Expect {
            const char* what;
            uint32_t off;
            uint32_t log2;
            uint64_t want;
        } const expect[] = {
            {"i64 add", W_ADD64, 3, total},
            {"i32 sub", W_SUB32, 2, (0ull - total) & 0xFFFFFFFFull},
            {"i32 add16", W_ADD16, 1, total & 0xFFFFull},
            {"i32 add8", W_ADD8, 0, total & 0xFFull},
            {"i64 add8", W_ADD8_64, 0, total & 0xFFull},
            {"i64 add32", W_ADD32_64, 2, (3ull * total) & 0xFFFFFFFFull},
            {"i64 cmpxchg loop", W_CAS64, 3, total},
            {"round barrier", W_BARRIER, 3, total},
            {"xchg lock", W_LOCK_XCHG, 2, 0},
            {"or8/xor8 lock", W_LOCK_OR8, 0, 0},
            {"cmpxchg16/and16 lock", W_LOCK_CAS16, 1, 0},
            {"under xchg lock", W_PLAIN_A, 3, total},
            {"under or8/xor8 lock", W_PLAIN_B, 3, total},
            {"under cmpxchg16/and16 lock", W_PLAIN_C, 3, total},
        };
        for (const Expect& e : expect) {
            uint64_t got = mem_read(m, e.off, e.log2);
            if (got != e.want) {
                std::fprintf(stderr,
                             "%s: %llu, want %llu\n",
                             e.what,
                             static_cast<unsigned long long>(got),
                             static_cast<unsigned long long>(e.want));
                rc = __LINE__;
            }
        }
        /* A compare-exchange that lost to the other thread was retried: with two
         * CPUs the rounds ran together, so the counts above were contended. */
        uint64_t retries = mem_read(m, W_CAS_TRIES, 3) - total;
        std::fprintf(stderr,
                     "test_warp_atomics: %llu contended compare-exchange retries in %llu rounds\n",
                     static_cast<unsigned long long>(retries),
                     static_cast<unsigned long long>(total));
        if (retries == 0u) {
            rc = __LINE__;
        }
    }
    inst[0].wasm.reset();
    inst[1].wasm.reset();
    for (Window& w : g_windows) {
        if (w.reserve != nullptr) {
            munmap(w.reserve, w.reserve_len);
        }
        w = Window();
    }
    close(fd);
    return rc;
}

/* --- Emission modes -------------------------------------------------------- */

/* Whether the host CPU implements FEAT_LSE, so code WARP emits with
 * vb::CpuFeature::AARCH64_LSE can run here. Always false on a host whose WARP
 * backend is not aarch64's. */
bool host_has_lse() {
#if defined(__aarch64__) && defined(__APPLE__)
    int lse = 0;
    size_t len = sizeof(lse);
    return sysctlbyname("hw.optional.arm.FEAT_LSE", &lse, &len, nullptr, 0) == 0 && lse != 0;
#elif defined(__aarch64__) && defined(__linux__)
    return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0u;
#else
    return false;
#endif
}

/* What the aarch64 backend emitted into a compiled binary: the 32-bit words
 * that encode an exclusive load or store of any size (LDAXR*, STLXR*), and
 * the LSE atomics, per access size (log2) and kind. The binary is scanned
 * whole, metadata included, so a mode that must emit none of a family checks
 * that no word of the binary looks like one. */
struct Emitted {
    uint32_t exclusive = 0u;
    /* [size][kind]: kind 0..4 = LDADDAL, LDCLRAL, LDEORAL, LDSETAL, SWPAL;
     * 5 = CASAL. */
    uint32_t lse[4][6] = {};
    uint32_t lse_total = 0u;
};

Emitted scan(vb::Span<uint8_t const> binary) {
    Emitted e;
    for (size_t at = 0; at + 4u <= binary.size(); at += 4u) {
        uint32_t w;
        std::memcpy(&w, binary.data() + at, 4u);
        uint32_t size = w >> 30;
        if ((w & 0x3FFFFC00u) == 0x085FFC00u || (w & 0x3FE0FC00u) == 0x0800FC00u) {
            ++e.exclusive; /* LDAXR{B,H}, STLXR{B,H} (Arm ARM C6.2) */
        } else if ((w & 0x3FE0FC00u) == 0x08E0FC00u) {
            ++e.lse[size][5]; /* CASAL{B,H} */
            ++e.lse_total;
        } else if ((w & 0x3FE00C00u) == 0x38E00000u) {
            /* LD<op>AL{B,H} / SWPAL{B,H}: o3 (bit 15) and opc (bits 14:12) */
            uint32_t o3_opc = (w >> 12) & 0xFu;
            if (o3_opc <= 3u) {
                ++e.lse[size][o3_opc];
                ++e.lse_total;
            } else if (o3_opc == 8u) {
                ++e.lse[size][4];
                ++e.lse_total;
            }
        }
    }
    return e;
}

/* Compiles `bytes` for `features` and scans the binary; *required is what the
 * binary records it needs (BinaryModule::getRequiredCpuFeatures). */
Emitted compile_and_scan(const Bytes& bytes, uint32_t features, uint32_t* required) {
    vb::WasmModule compiler(g_logger);
    compiler.setCpuFeatures(features);
    vb::WasmModule::CompileResult compiled =
        compiler.compile(vb::Span<uint8_t const>(bytes.data(), bytes.size()),
                         vb::Span<vb::NativeSymbol const>(),
                         false);
    vb::BinaryModule binary;
    binary.init(compiled.getModule().span());
    *required = binary.getRequiredCpuFeatures();
    return scan(compiled.getModule().span());
}

/* A module with one atomic load and nothing else to emit LSE for. */
Bytes build_load_only_module() {
    Bytes module = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    section(module, 1, {1, 0x60, 0, 1, 0x7F});
    section(module, 3, {1, 0});
    section(module, 5, {1, 0x01, 1, 1});
    section(module, 10, {1, 8, 0, OP_I32_CONST, 0, OP_ATOMIC, 0x10, 2, 0, OP_END});
    return module;
}

/* With LSE every read-modify-write is one LSE instruction: each kind at each
 * access size appears, no exclusive load or store does, and the binary records
 * that it requires FEAT_LSE. Without it the same module is LDAXR/STLXR loops
 * only and requires nothing. A module with no read-modify-write requires
 * nothing even when LSE is permitted. aarch64 backend only. */
int test_lse_mode_emits_lse_and_records_it() {
#if defined(__aarch64__)
    uint32_t required = 0xFFFFFFFFu;
    Emitted lse = compile_and_scan(g_bytes, vb::CpuFeature::AARCH64_LSE, &required);
    if (required != vb::CpuFeature::AARCH64_LSE || lse.exclusive != 0u) {
        std::fprintf(stderr, "lse: required %#x, %u exclusives\n", required, lse.exclusive);
        return __LINE__;
    }
    static const char* const kinds[] = {
        "LDADDAL", "LDCLRAL", "LDEORAL", "LDSETAL", "SWPAL", "CASAL"};
    for (uint32_t size = 0; size < 4u; ++size) {
        for (uint32_t kind = 0; kind < 6u; ++kind) {
            if (lse.lse[size][kind] == 0u) {
                std::fprintf(stderr, "lse: no %s of %u bytes emitted\n", kinds[kind], 1u << size);
                return __LINE__;
            }
        }
    }
    std::fprintf(stderr,
                 "test_warp_atomics: LSE mode emitted %u LSE instructions, 0 exclusives\n",
                 lse.lse_total);
    Emitted loops = compile_and_scan(g_bytes, 0u, &required);
    if (required != 0u || loops.lse_total != 0u || loops.exclusive == 0u) {
        std::fprintf(stderr,
                     "loops: required %#x, %u LSE, %u exclusives\n",
                     required,
                     loops.lse_total,
                     loops.exclusive);
        return __LINE__;
    }
    Emitted plain =
        compile_and_scan(build_load_only_module(), vb::CpuFeature::AARCH64_LSE, &required);
    if (required != 0u || plain.lse_total != 0u) {
        return __LINE__;
    }
    return 0;
#else
    std::fprintf(
        stderr,
        "test_warp_atomics: SKIP LSE encoding check: the host's WARP backend is not aarch64\n");
    return 0;
#endif
}

/* Runs `Case` with every module compiled for the LDAXR/STLXR loops. */
template <int (*Case)()> int with_loops() {
    g_cpu_features = 0u;
    return Case();
}

/* Runs `Case` with every module compiled for LSE, on a host that can execute
 * it; elsewhere the case is skipped and says so. */
template <int (*Case)()> int with_lse() {
    if (!host_has_lse()) {
        std::fprintf(
            stderr, "test_warp_atomics: SKIP LSE mode: the host CPU does not implement FEAT_LSE\n");
        return 0;
    }
    g_cpu_features = vb::CpuFeature::AARCH64_LSE;
    int rc = Case();
    g_cpu_features = 0u;
    return rc;
}

#define BOTH_MODES(function)                                                                       \
    {#function " [loops]", with_loops<function>}, {                                                \
        #function " [lse]", with_lse<function>                                                     \
    }

} // namespace

int main() {
    g_bytes = build_module();
    g_large_offset_bytes = build_large_offset_module();
    static const wasmos_test_case_t cases[] = {
        BOTH_MODES(test_every_opcode_matches_the_reference),
        BOTH_MODES(test_cmpxchg_compares_the_truncated_expected_value),
        BOTH_MODES(test_constant_address_and_live_values),
        BOTH_MODES(test_misaligned_and_out_of_bounds_accesses_trap),
        BOTH_MODES(test_wrong_alignment_immediate_is_rejected),
        BOTH_MODES(test_large_offsets_and_wrapping_addresses),
        BOTH_MODES(test_two_threads_lose_no_update),
        WASMOS_TEST_CASE(test_lse_mode_emits_lse_and_records_it),
    };
    vb::WasmModule::initEnvironment(std::malloc, hook_realloc, hook_free);
    int rc = 1;
    try {
        rc = wasmos_test_run_all(cases, static_cast<int>(sizeof(cases) / sizeof(cases[0])));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "test_warp_atomics: WARP threw: %s\n", error.what());
        rc = 1;
    }
    vb::WasmModule::destroyEnvironment();
    return rc;
}
