/* wasmos/nlib_facade.h - the facade runtime of a native-backed library
 * (wasmos_native_lib.h; docs/architecture/41-dynamic-libraries.md): what the
 * wasm side of every bridged call shares. The generated facade of a library
 * (scripts/gen_native_lib.py) calls it; nlib_facade.c is compiled into each
 * facade, so its imports bind to that library's own native payload. */
#ifndef WASMOS_NLIB_FACADE_H
#define WASMOS_NLIB_FACADE_H

#include <stdint.h>

#include "wasmos_native_lib.h"

/* A function pointer parameter of a bridged function (interface type
 * `funcref`), cast from and back to its real type by the caller and by the
 * generated callback dispatch. */
typedef void (*wasmos_nlib_funcref_t)(void);

/* Runs one of the library's callbacks: `callback` and `args` as the native
 * code named them (wasmos_nlib_reply_t), the result in *value. Returns 0, or
 * WASMOS_ERR_NLIB_BAD_CALLBACK for an id the library does not have. */
typedef int32_t (*wasmos_nlib_dispatch_t)(uint32_t callback, const uint64_t* args, uint64_t* value);

/* Completes a bridged call whose import answered `status` with `reply`: while
 * the native code asks for a callback, runs it -- the bridge allocator's
 * arena request itself, the library's own through `dispatch` -- and resumes
 * the fiber with its result. Returns the final status: WASMOS_NLIB_DONE with
 * the function's result in reply->value, or a negative packed code. A
 * callback `dispatch` refuses abandons the fiber. Hidden: each facade links
 * its own copy, bound to its own payload. */
__attribute__((visibility("hidden"))) int32_t wasmos_nlib_drive(int32_t status,
                                                                wasmos_nlib_reply_t* reply,
                                                                wasmos_nlib_dispatch_t dispatch);

/* Makes [ptr, ptr + len) addressable by the native code. A library instance's
 * window onto the link set's linear memory maps the pages that instance has
 * itself reached (docs/architecture/41-dynamic-libraries.md, "WARP: One
 * Instance per Module"), and native code makes no bounds check that would
 * extend it; the facade reads the range's last byte, which does. A range
 * outside the linear memory traps here. The generated facade calls it for the
 * reply record and for every pointer parameter whose length the interface
 * file gives. */
static inline void wasmos_nlib_touch(const void* ptr, uint32_t len) {
    if (ptr && len != 0u) {
        (void)*((const volatile uint8_t*)ptr + (len - 1u));
    }
}

#endif
