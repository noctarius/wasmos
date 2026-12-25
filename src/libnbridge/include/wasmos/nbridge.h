/* wasmos/nbridge.h - the bridge runtime of a native-backed library's native
 * payload (wasmos_native_lib.h; docs/architecture/41-dynamic-libraries.md).
 *
 * The facade calls a bridged function as a WARP import, on the process's
 * ring-3 stack. The function's generated thunk (scripts/gen_native_lib.py)
 * hands the call to wasmos_nbridge_enter, which runs it on a fiber: a stack of
 * the library's own, mapped by the loader. Library code therefore never runs
 * on the WARP stack, and never calls wasm code: a callback suspends the fiber
 * and returns to the facade, which runs the callback and resumes the fiber.
 *
 * One process thread runs wasm code at a time, so nothing here locks.
 * Native code is compiled for the general-purpose registers only.
 * TODO(#821): the kernel preserves the floating-point and vector registers of
 * ring-3 code across every kernel entry (docs/architecture/08, "FP/SIMD
 * state"); the flag stays until the native-backed libraries are checked
 * without it. */
#ifndef WASMOS_NBRIDGE_H
#define WASMOS_NBRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "wasmos_native_lib.h"

/* Arguments one bridged function takes, the reply record apart. */
#define WASMOS_NBRIDGE_MAX_ARGS 8u

/* A bridged function's body: runs on a fiber with the call's arguments, one
 * 64-bit slot each, and returns the value of a WASMOS_NLIB_DONE reply. */
typedef uint64_t (*wasmos_nbridge_body_t)(const uint64_t* args);

/* Runs `body` with the `nargs` slots at `args` (copied; at most
 * WASMOS_NBRIDGE_MAX_ARGS) on a free fiber and fills the reply record at
 * linear-memory offset `reply` when the fiber finishes or suspends in a
 * callback. `linmem` is the facade's linear-memory base, as the kernel's stub
 * passes it. Returns the call's status: WASMOS_NLIB_DONE,
 * WASMOS_NLIB_CALLBACK, WASMOS_ERR_NLIB_NO_FIBER when every fiber is in use,
 * or WASMOS_ERR_NLIB_BAD_POINTER for a reply record outside the linear
 * memory. Called on the WARP stack, by a thunk. */
int32_t wasmos_nbridge_enter(wasmos_nbridge_body_t body, const uint64_t* args, uint32_t nargs,
                             uint8_t* linmem, uint32_t reply);

/* Continues fiber `fiber` (wasmos_nlib_reply_t.fiber), suspended in a
 * callback, with `value` as the callback's result, and answers like
 * wasmos_nbridge_enter. WASMOS_ERR_NLIB_BAD_FIBER when `fiber` names no
 * suspended fiber. The body of the WASMOS_NLIB_RESUME_NAME export. */
int32_t wasmos_nbridge_resume(uint32_t fiber, uint64_t value, uint8_t* linmem, uint32_t reply);

/* Frees fiber `fiber`, suspended in a callback, without running it again: its
 * native frames are discarded, not unwound, so whatever they held stays held.
 * Returns 0 or WASMOS_ERR_NLIB_BAD_FIBER. The body of the
 * WASMOS_NLIB_ABANDON_NAME export. */
int32_t wasmos_nbridge_abandon(uint32_t fiber);

/* The WASMOS_NLIB_RESUME_NAME and WASMOS_NLIB_ABANDON_NAME exports, as WARP
 * V2 imports (params, results, ctx = the facade's linear-memory base): what a
 * library's export table names for them. */
void wasmos_nbridge_resume_v2(const uint8_t* params, uint8_t* results, void* ctx);
void wasmos_nbridge_abandon_v2(const uint8_t* params, uint8_t* results, void* ctx);

/* Suspends the calling fiber in callback `callback` with the `nargs` slots at
 * `args` (at most WASMOS_NLIB_CALLBACK_ARGS) and returns the value the facade
 * resumes it with. Called by library code, on a fiber only. */
uint64_t wasmos_nbridge_callback(uint32_t callback, const uint64_t* args, uint32_t nargs);

/* The native address of linear-memory offset `offset`; NULL for offset 0, the
 * facade's null pointer. */
void* wasmos_nbridge_ptr(uint32_t offset);

/* The linear-memory offset of native address `ptr`, which lies in the linear
 * memory; 0 for NULL. */
uint32_t wasmos_nbridge_offset(const void* ptr);

/* Whether [offset, offset + len) lies in the linear memory native code may
 * address (WASMOS_NLIB_LINMEM_LIMIT). */
int wasmos_nbridge_range_ok(uint32_t offset, uint64_t len);

/* The library's heap: blocks of the facade's linear memory, 16-byte aligned,
 * so a block is addressable by wasm code at wasmos_nbridge_offset of its
 * address. The heap grows by arenas the facade's allocator provides
 * (WASMOS_NLIB_CB_ARENA) and never returns one. A call that needs a new arena
 * suspends its fiber, so allocation that grows the heap works on a fiber
 * only; elsewhere it answers NULL. A block header rewritten by wasm code ends
 * the process or misplaces blocks inside the linear memory, never more
 * (src/libnbridge/native/nbridge_heap.c). */
void* wasmos_nbridge_malloc(size_t size);
void* wasmos_nbridge_calloc(size_t count, size_t size);
void wasmos_nbridge_free(void* ptr);

/* The fiber configuration a library's descriptor names, when its interface
 * file gives none. */
#define WASMOS_NBRIDGE_DEFAULT_FIBERS 4u
#define WASMOS_NBRIDGE_DEFAULT_STACK 0x10000u

#endif
