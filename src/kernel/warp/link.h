/* warp/link.h - WARP host-call registration declarations.
 *
 * C interface: warp_link_init() — called once from kmain.
 *
 * C++ interface: warp_wasmos_symbols_ring3() / warp_bind_module() — called from
 *                warp_driver.cpp when compiling and instantiating modules. */
#ifndef WASMOS_WARP_LINK_H
#define WASMOS_WARP_LINK_H

#include "boot.h"
#include "wasm_driver.h"

#ifdef __cplusplus
#include "src/WasmModule/WasmModule.hpp"
#include "src/core/common/NativeSymbol.hpp"
#include "src/core/common/Span.hpp"

/* The only symbol table: DYNAMIC_LINK, for ring-3 execution.  ptr fields are
 * user-space HC trampoline VAs (WARP_R3_HC_TRAMPOLINE + hc_id × 8) instead of
 * kernel function pointers.  Both module init paths take it — the AOT load and
 * the JIT compile, which finishes through initFromCompiledBinary and so also
 * rejects STATIC linkage.  Ring 3 is not a build-time choice, so there is no
 * kernel-function-pointer variant to pick instead. */
vb::Span<vb::NativeSymbol const> warp_wasmos_symbols_ring3(void);

/* Binds the compiled WasmModule to the per-PID call context so that V1 host
 * functions can resolve linear-memory offsets via getLinearMemoryRegion.
 * `module` is borrowed: the context stores the pointer and the module stores the
 * context back (setContext), so the module must outlive the context, and
 * wasm_driver_stop must delete the module before warp_ctx_release_pid drops the
 * entry.  A pid of 0, or an allocation failure in the context table, is a silent
 * no-op — the module is then left with no context and host calls resolve nothing. */
void warp_bind_module(vb::WasmModule* module, uint32_t pid);

/* Binds `driver`, the started driver of a link set (wasm_driver_t::link_set),
 * to `pid`'s call context, so the dl_load and dl_sym host calls reach the link
 * set; nullptr unbinds it, which wasm_driver_stop does before freeing the link
 * set. A pid without a context is a no-op. */
void warp_bind_driver(uint32_t pid, wasm_driver_t* driver);

/* Create-or-get the per-pid WARP call context and return it as the opaque `void*`
 * WasmModule::setContext takes.  Returns nullptr for pid 0 or when the context table
 * cannot allocate.  The address is stable for the pid's lifetime (the hashmap relinks
 * nodes on rehash, it does not move them) and is invalidated by warp_ctx_release_pid /
 * warp_release_pid. */
void* warp_context_for_pid(uint32_t pid);

/* Release the per-process WARP call context for `pid` on process exit. */
void warp_ctx_release_pid(uint32_t pid);

extern "C" {
#endif

/* Publish `boot_info` to the host calls that read it (ACPI RSDP, boot modules, boot
 * config, initfs) and initialise the per-pid IPC/FS/block side tables and the context
 * table.  The pointer is borrowed and must outlive every WASM process.  Call once from
 * kernel init, before any module is compiled or bound. */
void warp_link_init(const boot_info_t* boot_info);

/* Unmap the firmware tables `pid`'s phys_map windows placed in its linear-memory
 * slot, ahead of any decommit of that slot (which frees every frame mapped there).
 * wasm_driver_stop calls it before deleting the module, warp_release_pid before
 * releasing the heap.  Idempotent. */
void warp_phys_map_release_pid(uint32_t pid);

/* 1 when [offset, offset + size) of `pid`'s linear memory intersects a window
 * placed there (an xfer-buffer window, read-only or writable, a block-buffer
 * window, a mapped region or a phys_map window), else 0. Windows are placed
 * and detached on the process's own thread or detached by a revoke, so a range
 * the process's thread finds clear stays clear until that thread places a
 * window. */
int warp_linmem_window_overlaps(uint32_t pid, uint32_t offset, uint32_t size);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /* WASMOS_WARP_LINK_H */
