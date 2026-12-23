/* wasmos_native_lib.h - the ABI of a native-backed library
 * (docs/architecture/41-dynamic-libraries.md): a library package (.wlp) whose
 * wasm module, the facade, calls native code the same package carries for the
 * running architecture (wasmos_wap_format.h, WASMOS_APP_COMPILED_KIND_NATIVE).
 *
 * Shared by everything on either side of that boundary: the kernel loader
 * (src/kernel/native_lib.c), the bridge runtime linked into a native payload
 * (src/libnbridge/native), the facade runtime linked into the wasm module
 * (src/libnbridge/facade), the generator (scripts/gen_native_lib.py) and the
 * host unit tests. Depends on <stdint.h> only.
 *
 * The payload is a self-contained ELF64 shared object (ET_DYN) of the record's
 * machine, linked at address 0: no undefined symbol, no dynamic relocation
 * other than the relative one (R_X86_64_RELATIVE, R_AARCH64_RELATIVE), a
 * SysV hash table (DT_HASH), and no segment both writable and executable. Its
 * dynamic symbol table is its export table. A native consumer resolves the
 * library's own C API there; the facade's side of it is one data symbol,
 * WASMOS_NLIB_DESCRIPTOR_SYMBOL, a wasmos_nlib_descriptor_t. The kernel maps
 * the image into the loading process's ring-3 address space, relocates it,
 * maps the fiber stacks the descriptor asks for, and binds each function the
 * facade imports from module WASMOS_NLIB_IMPORT_MODULE to the descriptor's
 * export of that name and signature. The kernel runs none of the payload's
 * code itself.
 */
#ifndef WASMOS_NATIVE_LIB_H
#define WASMOS_NATIVE_LIB_H

#include <stdint.h>

/* The version of everything in this header. A compiled record of kind NATIVE
 * names it, and a payload built against another version is not loaded. */
#define WASMOS_NLIB_ABI_VERSION 1u

/* The import module whose functions a facade takes from its own package's
 * native payload. Reserved: no host call and no link-set member defines a
 * symbol in it. */
#define WASMOS_NLIB_IMPORT_MODULE "wasmos:native"

/* The dynamic symbol naming the payload's wasmos_nlib_descriptor_t. */
#define WASMOS_NLIB_DESCRIPTOR_SYMBOL "wasmos_nlib_descriptor"

/* wasmos_nlib_descriptor_t.magic: "NLIB", little-endian. */
#define WASMOS_NLIB_MAGIC 0x42494C4Eu

/* Bounds the loader enforces on a descriptor. A fiber stack is a whole number
 * of 4 KiB pages. */
#define WASMOS_NLIB_MAX_FIBERS 16u
#define WASMOS_NLIB_MIN_FIBER_STACK 0x4000u
#define WASMOS_NLIB_MAX_FIBER_STACK 0x100000u
#define WASMOS_NLIB_MAX_EXPORTS 4096u
#define WASMOS_NLIB_NAME_MAX 127u
/* The largest image the loader maps: the span of the payload's PT_LOAD
 * segments. */
#define WASMOS_NLIB_MAX_IMAGE 0x40000000ull

/* The descriptor, in a writable segment. Every
 * address field holds a virtual address of the loaded image (the relative
 * relocations make them so).
 *
 * fiber_base is written by the loader: the user virtual address of the
 * library's fiber region. Fiber i (0 <= i < fiber_count) owns
 * [fiber_base + i * (fiber_stack_bytes + 4096), +fiber_stack_bytes + 4096): one
 * page that is never mapped, then its stack, so a stack overflow faults instead
 * of reaching another stack. The stack pointer starts at the slot's end. */
typedef struct {
    uint32_t magic;       /* WASMOS_NLIB_MAGIC */
    uint32_t abi_version; /* WASMOS_NLIB_ABI_VERSION */
    uint32_t fiber_count;
    uint32_t fiber_stack_bytes;
    uint64_t fiber_base;
    uint64_t exports; /* wasmos_nlib_export_t[export_count] */
    uint32_t export_count;
    uint32_t reserved; /* 0 */
} wasmos_nlib_descriptor_t;

/* One function the facade may import. `name` is the import's field name and
 * `signature` its WARP signature string, both NUL-terminated: '(' then one
 * letter per parameter, ')' then one per result; i = i32, I = i64, f = f32,
 * F = f64. `fn` is called by WARP's V2 import convention with the platform's C
 * calling convention:
 *
 *     void fn(const uint8_t* params, uint8_t* results, uint8_t* linmem);
 *
 * params and results are 8-byte slots in signature order. An i32 occupies the
 * low 4 bytes of its slot and the other 4 are unspecified, in both directions.
 * `linmem` is the user address of byte 0 of the facade instance's linear
 * memory; the kernel's per-import stub supplies it in place of WARP's context
 * argument. A function pointer of the facade or of any other module of the link
 * set is not callable from native code (wasmos_nlib_reply_t). */
typedef struct {
    uint64_t name;
    uint64_t signature;
    uint64_t fn;
} wasmos_nlib_export_t;

/* The linear memory a native function may address through `linmem`: offsets
 * below this. The facade's window is 2 GiB of reserved address space of which
 * only the pages the facade instance has itself accessed are mapped, so native
 * code touches only ranges the facade handed it (wasmos_nlib_touch). */
#define WASMOS_NLIB_LINMEM_LIMIT 0x80000000ull

/* Status of a bridged call: the i32 every bridged import returns. A negative
 * status is a packed error (abi/errors.yaml, domain nlib, or a code of the
 * library's own). */
#define WASMOS_NLIB_DONE 0
#define WASMOS_NLIB_CALLBACK 1

/* Arguments one callback carries. */
#define WASMOS_NLIB_CALLBACK_ARGS 6u

/* The reply record of a bridged call, in the facade's linear memory; the facade
 * passes its address as the import's last parameter.
 *
 * DONE:     `value` is the function's result (0 for none).
 * CALLBACK: the native function is suspended on fiber `fiber` and asks the
 *           facade to run callback `callback` with `args`. The facade runs it
 *           as ordinary wasm code and passes its result to the library's
 *           resume import, which continues the fiber and answers like the
 *           original call. A suspended fiber holds native frames: the facade
 *           resumes it until it answers DONE.
 * Native code never calls wasm code; this record is the only way from native
 * code into the link set. */
typedef struct {
    uint64_t value;
    uint32_t fiber;
    uint32_t callback;
    uint64_t args[WASMOS_NLIB_CALLBACK_ARGS];
} wasmos_nlib_reply_t;

/* Callback ids at and above this belong to the bridge runtime; a library's own
 * are below it. */
#define WASMOS_NLIB_CB_RESERVED 0xFFFF0000u
/* The bridge allocator needs memory: args[0] is the least number of bytes. The
 * facade runtime answers with a block of its allocator's it never frees,
 * ((uint64_t)size << 32) | offset, or 0 when it has none. */
#define WASMOS_NLIB_CB_ARENA 0xFFFF0001u

/* The name and signature of the resume import every native-backed library
 * exports: resume(fiber: i32, value: i64, reply: i32) -> status. */
#define WASMOS_NLIB_RESUME_NAME "__wasmos_nlib_resume"
#define WASMOS_NLIB_RESUME_SIGNATURE "(iIi)i"

/* The abandon import every native-backed library exports:
 * abandon(fiber: i32) -> 0 or a packed error. It frees a suspended fiber
 * without running it again; the native frames on it are discarded, not
 * unwound. */
#define WASMOS_NLIB_ABANDON_NAME "__wasmos_nlib_abandon"
#define WASMOS_NLIB_ABANDON_SIGNATURE "(i)i"

#endif
