#ifndef WASMOS_KERNEL_HOSTCALL_DL_H
#define WASMOS_KERNEL_HOSTCALL_DL_H

#include <stdint.h>

#include "wasm_driver.h"

/*
 * hostcall_dl.h — loading a library into a running link set: the dl_load and
 * dl_sym host calls (abi/hostcalls.yaml; docs/architecture/41-dynamic-
 * libraries.md, "dlopen"). The WARP wrappers resolve the guest pointers and
 * the caller's transfer buffer; the runtime links the library.
 */

/* The guest record wasmos_dl_load_t (src/libc/include/wasmos/api.h), field for
 * field. Changing either side without the other misreads the record. */
typedef struct {
    uint32_t version;
    uint32_t memory_base;
    uint32_t memory_size;
    uint32_t memory_align;
    uint32_t status;
    uint32_t handle;
    uint32_t soname_len;
    uint32_t needed_len;
    uint32_t start;
    uint32_t relocs;
    uint32_t ctors;
    char soname[64];
    char needed[64];
} hostcall_dl_load_t;

_Static_assert(sizeof(hostcall_dl_load_t) == 172u, "hostcalls.yaml dl_load.req bytes: 172");

#define HOSTCALL_DL_LOAD_VERSION 2u
#define HOSTCALL_DL_LOADED 0u
#define HOSTCALL_DL_NEED_MEMORY 1u
#define HOSTCALL_DL_NEED_LIBRARY 2u
#define HOSTCALL_DL_MAIN 1u
/* WASMOS_DL_SYMBOL_MAX: the longest name dl_sym looks up. */
#define HOSTCALL_DL_SYMBOL_MAX 4096u

#ifdef __cplusplus
extern "C" {
#endif

/* Checks the request (its version, and a soname of 1 to 64 bytes with no '/'
 * or NUL) and sets *out_handle to the handle of the library it names when
 * `driver`'s link set has loaded it, else to 0. Returns 0,
 * WASMOS_ERR_DL_BAD_REQUEST, or WASMOS_ERR_DL_NOT_LINK_SET for a driver
 * without a link set. */
int32_t wasm_driver_dl_lookup(wasm_driver_t* driver, const hostcall_dl_load_t* req,
                              uint32_t* out_handle);

/* Links the library package `package` (`size` bytes of kernel pages starting
 * at physical `package_phys`, `package_pages` of them) into `driver`'s link
 * set as req->soname, on the thread of the process that owns the driver,
 * which is in a host call: req->status is LOADED with req->handle, start,
 * relocs and ctors set; or NEED_MEMORY or NEED_LIBRARY with the answer's fields set.
 * Returns 0 or a packed code. The pages are the driver's from the call on,
 * whatever it returns: kept by the link set once the library's instance
 * exists, freed otherwise. */
int32_t wasm_driver_dl_load(wasm_driver_t* driver, uint64_t package_phys, uint64_t package_pages,
                            uint32_t size, hostcall_dl_load_t* req);

/* The value of export `name` (`len` bytes) of library `handle` of `driver`'s
 * link set, or of a module it needs (HOSTCALL_DL_MAIN: of any module): a
 * function's table slot, given one on its first lookup, or a data symbol's
 * address. Returns 0, WASMOS_ERR_DL_BAD_HANDLE, WASMOS_ERR_DL_UNRESOLVED,
 * WASMOS_ERR_DL_NOT_LINK_SET, or WASMOS_ERR_DL_LAYOUT when the table cannot
 * grow. */
int32_t wasm_driver_dl_sym(wasm_driver_t* driver, uint32_t handle, const uint8_t* name,
                           uint32_t len, uint32_t* out_value);

#ifdef __cplusplus
}
#endif

#endif
