/* native_driver.h - Kernel-side loaders for native (ELF) driver and service
 * payloads, and the native API cores they share with the ring-3 system calls.
 * A package whose header names WASMOS_NATIVE_SYSCALL_ABI_TAG is loaded for
 * ring 3 (native_driver_load_ring3) and reaches the kernel through system
 * calls only; an untagged one is run in ring 0 (native_driver_start) on a
 * kernel-built wasmos_driver_api_t (src/drivers/include/wasmos_native_driver.h)
 * until every image is moved (#175). wasmos_app_native_privilege decides. */
#ifndef WASMOS_KERNEL_NATIVE_DRIVER_H
#define WASMOS_KERNEL_NATIVE_DRIVER_H

#include <stdint.h>
#include "wasmos_native_driver.h"
#include "wasmos_spawn_info.h"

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

/* Where a ring-3 native image loaded by native_driver_load_ring3 starts. */
typedef struct {
    uint64_t entry_pc;  /* the image's ELF entry: the start file's _wasmos_native_start */
    uint64_t stack_top; /* one past the top of its main-thread stack, 16-byte aligned */
} native_ring3_image_t;

/* Load the ELF image elf_data/elf_size, built for ring 3
 * (docs/architecture/13-runtime-and-packaging.md, "Native Payloads"), into
 * context_id's address space without entering it; native_driver_enter_ring3
 * enters it at out->entry_pc on out->stack_top.
 *
 * The image first passes native_image_check_ring3 (native_image.h) for this
 * machine and the window [MM_USER_IMAGE_BASE, MM_USER_IMAGE_BASE +
 * MM_USER_IMAGE_SIZE). Each run of pages native_image_plan_ring3 names gets
 * zeroed frames of its own, filled with its file bytes through the physmap and
 * recorded at its link address as a user region (MEM_REGION_CODE,
 * MEM_REGION_FLAG_USER plus the read, write and execute permissions its
 * p_flags name, write dropped for RELRO pages) that owns the frames, so
 * mm_context_destroy frees them. Nothing is mapped: each page arrives at first
 * touch. The main-thread stack is an anonymous region of stack_bytes (rounded
 * up to whole pages; 0 means 64 KiB) from MM_USER_NATIVE_STACK_BASE's window,
 * with an unmapped page below it. elf_data is only read during the call.
 *
 * Returns 0, or WASMOS_ERR_APP_START_NATIVE_LOAD -- logged with its reason --
 * for an image the check refuses, or no memory for a run or the stack. On a
 * failure the regions already recorded stay with the context, which the
 * failed start's reap destroys. */
int32_t native_driver_load_ring3(uint32_t context_id, const uint8_t* elf_data, uint32_t elf_size,
                                 const char* name, uint32_t stack_bytes, native_ring3_image_t* out);

/* Enter the image native_driver_load_ring3 loaded into the calling process,
 * in user mode at entry_pc on stack_top (process_enter_user, process.h). Does
 * not return; the process ends through the EXIT system call or a fault.
 * Returns only when the entry is refused: WASMOS_ERR_APP_ENTRY_START_FUNCTION,
 * the app_entry code wasmos_app_call_entry promises, with process_enter_user's
 * reason logged. */
int32_t native_driver_enter_ring3(uint64_t entry_pc, uint64_t stack_top);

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

/* -------------------------------------------------------------------------
 * Native API cores.
 *
 * The operations of the native driver API that are more than one call into
 * another subsystem. Each takes the calling process's context explicitly and
 * returns 0 or a packed abi/errors.yaml code. Two callers share them: the
 * ring-0 wasmos_driver_api_t entries (nd_* in native_driver.c), which resolve
 * the current process, and the ring-3 system calls (sys_native_* in
 * syscall_native.c, abi/syscalls.yaml), which pass the process the dispatcher
 * resolved. No core dereferences a caller-supplied address.
 * ------------------------------------------------------------------------- */

/* The most bytes one native_console_write_chunk call writes. */
#define NATIVE_CONSOLE_CHUNK_MAX 127u

/* Write the first min(len, NATIVE_CONSOLE_CHUNK_MAX) bytes at `bytes`, kernel
 * memory, to text slot `tty` (console_write_tty). A NULL pointer or a zero
 * length writes nothing. The bytes of one call reach the console contiguously;
 * two calls are not ordered against another writer, so a write a caller splits
 * into chunks can interleave with another process's at a chunk boundary. */
void native_console_write_chunk(uint32_t tty, const char* bytes, uint32_t len);

/* Acquire a transfer-buffer object of `kind` (BUFFER_KIND_TRANSFER or
 * BUFFER_KIND_FRAMEBUFFER) of at least `size` bytes for driver_ctx and map it
 * read-write into that context's device window; the mapping is recorded as a
 * user region, so mm_user_access reaches a TRANSFER object's bytes. Stores the
 * mapping's address and the object's buffer id.
 *
 * WASMOS_INVAL for a zero size or a NULL out pointer,
 * WASMOS_ERR_XFER_BUFFER_INVALID_KIND, WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT
 * for a context without an address space, WASMOS_FULL at the context's mapping
 * quota, WASMOS_NOMEM, WASMOS_ERR_KERNEL_NO_WINDOW,
 * WASMOS_ERR_XFER_BUFFER_NO_BACKING, WASMOS_ERR_KERNEL_MAP_FAILED, or
 * xfer_buffer_acquire's code. Capability checks are the caller's. */
int32_t native_xfer_buffer_acquire(uint32_t driver_ctx, uint32_t kind, uint32_t size,
                                   uint64_t* out_virt, uint32_t* out_buffer_id);

/* Non-zero when driver_ctx holds a mapped object of `kind` that it acquired
 * through native_xfer_buffer_acquire and has not released. */
int native_xfer_buffer_owns_mapped_kind(uint32_t driver_ctx, uint32_t kind);

/* Map the TRANSFER object `buffer_id` lent to driver_ctx as `borrow_id`, with
 * the borrow's rights, and store the mapping's address. The mapping holds a
 * reference on the object's frames until the borrow ends, after which it reads
 * zeros (native_driver_xfer_windows_revoked), and lasts until
 * native_xfer_buffer_unmap_borrowed or the context's teardown.
 *
 * WASMOS_INVAL for a zero id or a NULL out pointer,
 * WASMOS_ERR_XFER_BUFFER_INVALID_KIND, WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT,
 * WASMOS_ERR_XFER_BUFFER_NOT_FOUND when the borrow is of another object,
 * WASMOS_ERR_XFER_BUFFER_ALREADY_MAPPED, WASMOS_FULL, WASMOS_NOMEM,
 * WASMOS_ERR_KERNEL_NO_WINDOW, WASMOS_ERR_KERNEL_MAP_FAILED, or the code of
 * xfer_buffer_get_borrowed / xfer_buffer_cpu_pin. */
int32_t native_xfer_buffer_map_borrowed(uint32_t driver_ctx, uint32_t kind, uint32_t buffer_id,
                                        uint32_t borrow_id, uint64_t* out_virt);

/* Remove driver_ctx's mapping of `borrow_id` and drop what it holds. 0,
 * WASMOS_INVAL for a zero context or id, or WASMOS_ERR_XFER_BUFFER_NOT_MAPPED. */
int32_t native_xfer_buffer_unmap_borrowed(uint32_t driver_ctx, uint32_t borrow_id);

/* The size in bytes of the object behind driver_ctx's mapping of `borrow_id`
 * -- including one whose borrow ended and now reads zeros -- or 0 when there
 * is no such mapping. */
uint32_t native_xfer_buffer_borrowed_size(uint32_t driver_ctx, uint32_t borrow_id);

/* Lend the TRANSFER object `buffer_id`, owned by driver_ctx, to the context
 * that owns `grantee_endpoint` with rights `flags` (BUFFER_BORROW_READ |
 * BUFFER_BORROW_WRITE, optionally with BUFFER_BORROW_OFFER), and store the
 * grantee's borrow id. WASMOS_INVAL for no or unknown flags, WASMOS_NOENT for
 * an endpoint with no live owner (a kernel-owned one included), or the code of
 * xfer_buffer_get_owned / xfer_buffer_borrow. An OFFER borrow is
 * xfer_buffer_borrow_offer and answers its codes. */
int32_t native_xfer_buffer_borrow(uint32_t driver_ctx, uint32_t grantee_endpoint,
                                  uint32_t buffer_id, uint32_t flags, uint32_t* out_borrow_id);

/* Revoke a borrow driver_ctx granted, with everything derived from it. 0 or the
 * code of xfer_buffer_get_lent / xfer_buffer_unborrow. */
int32_t native_xfer_buffer_unborrow(uint32_t driver_ctx, uint32_t borrow_id);

/* Unmap and destroy the object `buffer_id` driver_ctx acquired, revoking every
 * borrow of it. 0, WASMOS_INVAL for id 0, WASMOS_ERR_XFER_BUFFER_NOT_MAPPED
 * when the context holds no acquired mapping with that id, or
 * xfer_buffer_release_owned's code. */
int32_t native_xfer_buffer_release(uint32_t driver_ctx, uint32_t buffer_id);

/* The borrow through which the owner of `lender_endpoint` lent context_id the
 * object `buffer_id` with at least `flags` (xfer_buffer_check_lent). 0 with
 * the id stored, WASMOS_NOENT for an endpoint with no live owner, or that
 * function's code. */
int32_t native_xfer_buffer_lent_borrow(uint32_t context_id, uint32_t buffer_id,
                                       uint32_t lender_endpoint, uint32_t flags,
                                       uint32_t* out_borrow_id);

/* native_xfer_buffer_lent_borrow keyed by the lender's context: the borrow
 * through which `lender_context` lent context_id the object `buffer_id` with
 * at least `flags` (xfer_buffer_check_lent). 0 with the id stored, or that
 * function's code. A completion channel is keyed by its client's context,
 * whose endpoints may be gone while its borrows still stand
 * (docs/architecture/33-completion-ports.md, "Result targets"). */
int32_t native_xfer_buffer_lent_borrow_context(uint32_t context_id, uint32_t buffer_id,
                                               uint32_t lender_context, uint32_t flags,
                                               uint32_t* out_borrow_id);

/* The size of the object behind the borrow `borrow_id` context_id holds as
 * borrower, mapped or not (xfer_buffer_borrow_size): the size (> 0), or
 * WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW / _INVALID_CONTEXT. */
int32_t native_xfer_buffer_borrow_size(uint32_t context_id, uint32_t borrow_id);

/* 1 or 0 for whether the owner of `endpoint` holds capability `cap`
 * (capability_kind_t); WASMOS_INVAL for an endpoint above INT32_MAX or an
 * unknown capability; WASMOS_NOENT for an endpoint with no live owner, a
 * kernel-owned one included. Answers as the ipc_endpoint_has_cap host call. */
int32_t native_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap);

/* One `width`-byte (1 or 2) access to I/O port `port` on behalf of context_id,
 * with the gate the io_in and io_out host calls apply: WASMOS_ERR_IO_BAD_PORT
 * above 0xFFFF, WASMOS_ERR_IO_NOT_AUTHORIZED unless policy_authorize_io admits
 * every byte, WASMOS_ERR_IO_NO_PORT_SPACE on an architecture without port I/O.
 * WASMOS_INVAL for another width, a NULL out pointer, or a value wider than
 * the access. */
int32_t native_io_port_read(uint32_t context_id, uint32_t port, uint32_t width, uint32_t* out);
int32_t native_io_port_write(uint32_t context_id, uint32_t port, uint32_t width, uint32_t value);

/* 0 when `caller` may use the framebuffer: the `mmio.map` capability, as the
 * framebuffer_map host call requires (policy_authorize); -1 otherwise.
 * Defined in syscall_native.c; the gate of the native system calls and of the
 * ring-0 table entries framebuffer_info, framebuffer_pixel and
 * framebuffer_set_geometry (#762). */
struct process;
int sys_native_framebuffer_allowed(const struct process* caller);

/* framebuffer_set_geometry for the registered framebuffer driver: context_id
 * must own the framebuffer console endpoint the process manager recorded, else
 * WASMOS_ERR_KERNEL_NOT_AUTHORIZED. Otherwise framebuffer_set_geometry's
 * code. */
int32_t native_framebuffer_set_geometry(uint32_t context_id, uint32_t width, uint32_t height,
                                        uint32_t stride);

/* A process's startup record as native_spawn_info_view found it. */
typedef struct {
    wasmos_spawn_info_t header; /* a copy; args_len is the list's full length */
    const uint8_t* args;        /* kernel address of the argument list, or NULL */
    uint32_t args_whole_len;    /* bytes of `args` that are whole arguments and
                                 * fit the caller's capacity */
} native_spawn_info_view_t;

/* Locate the startup record in the spawn-info buffer `spawn_info_buffer_id`
 * that context_id owns (wasmos_spawn_info.h). The header is copied out, since
 * the process can write its buffer. With args_cap non-zero, `args` and
 * args_whole_len name the leading whole arguments that fit in args_cap bytes;
 * the bytes stay in the process's buffer, so a caller copies exactly
 * args_whole_len of them and treats them as untrusted.
 *
 * 0; WASMOS_NOENT when the context has no spawn-info buffer;
 * WASMOS_ERR_KERNEL_BAD_SPAWN_INFO for a buffer smaller than the header, a
 * wrong magic, or an argument list that leaves the buffer; WASMOS_INVAL for a
 * NULL out. */
int32_t native_spawn_info_view(uint32_t context_id, uint32_t spawn_info_buffer_id,
                               uint32_t args_cap, native_spawn_info_view_t* out);

#endif
