/* native_driver.h - Kernel-side loader for native (ring-0 ELF) driver payloads.
 * Native drivers run privileged code directly in kernel address space and use a
 * thin wasmos_driver_api_t struct (src/drivers/include/wasmos_native_driver.h)
 * for kernel service access instead of WASM host calls.  Only
 * WASMOS_APP_FLAG_NATIVE | WASMOS_APP_FLAG_NEEDS_PRIV payloads are loaded
 * through this path. */
#ifndef WASMOS_KERNEL_NATIVE_DRIVER_H
#define WASMOS_KERNEL_NATIVE_DRIVER_H

#include "wasmos_native_driver.h"

/* Load the ELF binary from elf_data/elf_size into context_id's address space,
 * build the driver API struct, and call the driver's initialize() entry point.
 * CR3 is switched to the driver's root table across the call, because the ELF
 * is mapped only in that address space; kernel callbacks stay reachable through
 * the shared higher-half PML4 entry.
 *
 * init_argv/init_argc are ignored: drivers read their startup values from
 * api->spawn_info(). Returns 0 once initialize() has run, with what it returned
 * in *out_entry_status (NULL discards it); WASMOS_ERR_DRIVER_ABI_MISMATCH when
 * it returned -2, the driver's rejection of the ABI version; or
 * WASMOS_ERR_APP_START_NATIVE_LOAD if the ELF could not be validated, loaded,
 * or entered. */
int native_driver_start(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                        const char* name, const uint32_t* init_argv, uint32_t init_argc,
                        int32_t* out_entry_status);

/* Return the number of heap bytes committed by the native driver in pid. */
uint64_t native_driver_heap_committed_bytes(uint32_t pid);

/* Release the native driver heap for pid (called on process exit). */
void native_driver_heap_release(uint32_t pid);

/* Release every borrow mapping a dying context holds. Called from process
 * teardown alongside the other per-context release hooks. */
void native_driver_release_owner(uint32_t owner_context_id);

/* The native half of the xfer_buffer revoke hook (xfer_buffer.h): detach every
 * borrowed mapping a native service holds over `buffer_id` (every object for
 * 0) whose borrow ended, by swapping zeroed frames in under it, and drop its
 * reference on the object's frames. */
void native_driver_xfer_windows_revoked(uint32_t buffer_id);

#endif
