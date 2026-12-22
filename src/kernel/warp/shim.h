/* warp/shim.h - Kernel-side ABI shim declarations for the WARP JIT runtime.
 *
 * Mirrors the interface exposed by wasm3/shim.h so callers can be switched
 * between runtimes via WASMOS_WASM_RUNTIME without changing call sites.
 * The bodies live in warp/shim.cpp; the C++ ABI they depend on (operator
 * new/delete in warp/shim.cpp, the __cxa_* stubs in warp/cxx_abi.cpp) is part
 * of the same runtime block. */
#ifndef WASMOS_WARP_SHIM_H
#define WASMOS_WARP_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Create or overwrite the per-pid heap configuration.  `initial_size` is the app's
 * declared linear-memory footprint in bytes and doubles as the map_auto scan ceiling
 * once the linmem block moves into its VA slot; `max_size` is the growth cap in bytes.
 * Neither is rounded or clamped here.  A pid of 0 is ignored.  The first call also
 * installs the kernel allocator into vb::WasmModule::initEnvironment and creates the
 * per-pid table, so it must run before any module is constructed for that pid. */
void warp_heap_configure(uint32_t pid, uint64_t initial_size, uint64_t max_size);

/* Bind this CPU's WARP allocator to `pid` and return the pid it displaced, which the
 * caller must hand back to warp_heap_restore_pid to unwind the binding.  Every
 * allocation made on this CPU until then is charged to `pid`; a pid of 0 unbinds.
 * Takes no lock and disables no preemption. */
uint32_t warp_heap_bind_pid(uint32_t pid);
/* Restore the CPU-local allocator binding saved by warp_heap_bind_pid. */
void warp_heap_restore_pid(uint32_t previous_pid);

/* Enter/leave a WARP runtime region for `pid`: exactly the bind/restore pair above.
 * No lock is taken, so several CPUs can be inside WARP at once; the definition lists
 * what synchronises the state they share.  Unlike wasm3_runtime_enter these do NOT
 * disable preemption, because a ring-3 WARP guest must stay timer-preemptible. */
uint32_t warp_runtime_enter(uint32_t pid);
void warp_runtime_leave(uint32_t previous_pid);

/* Drop all per-pid heap state on process exit: frees the dedicated-VA linmem slot
 * (idempotent with the synchronous teardown in warp_kfree) and removes the config
 * entry.  A pid of 0 is ignored.  Safe to call for a pid that was never configured. */
void warp_heap_release(uint32_t pid);

/* Test whether the WARP allocator can currently satisfy a `size`-byte block: allocates
 * and immediately frees one.  Returns 0 when it can, -1 when the allocation failed.
 * Charged to whichever pid this CPU is bound to.  No in-tree caller. */
int warp_heap_probe_growth(size_t size);

/* Dedicated-VA linmem slot: arm the one-shot pid hint before the module's first
 * linmem-allocating probe; read the reserved capacity back to bound map_auto. */

/* Arm the one-shot hint naming the pid whose next page-backed reallocation is the
 * linear-memory block, so that block is moved into a dedicated reserved-VA slot with a
 * pinned base.  A non-zero `reserve_bytes` arms it; the value itself only has to be
 * non-zero, because the slot is the fixed WARP_LINMEM_VA_STRIDE window.  The hint is
 * claimed by whichever CPU is bound to `pid` (CAS), so a spawn on another CPU cannot
 * steal it, and it is consumed by the first claiming growth — call it immediately
 * before the runtime-setup phase, never before compilation, or a compiler scratch
 * buffer takes the slot instead. */
void warp_linmem_reserve_hint(uint32_t pid, uint64_t reserve_bytes);

/* Make the block the armed hint (warp_linmem_reserve_hint) moves an instance of a
 * dylink.0 link set (docs/architecture/41-dynamic-libraries.md) whose basedata is
 * `basedata_length` bytes (a multiple of 4 KiB, Basedata::length). The main
 * module's block (`member` 0) is the link set's memory: it commits the frames. A
 * library's block (`member` 1) is a member slot whose linear-memory pages are
 * those frames, committed through the main block's slot when a member reaches
 * them first; the main block must already be in its slot. Call right after
 * warp_linmem_reserve_hint, for the same pid. */
void warp_linmem_link_set_hint(uint32_t pid, uint32_t basedata_length, int member);

/* Linear-memory capacity in bytes `pid` can commit without relocating: the ceiling
 * the overlay mapper scans to when it places a window above the module's formal
 * memory size.  The slot's capacity once the block has moved into its VA slot, or
 * while that move is armed (the mapper's own commit probe is the growth that
 * performs it); 0 for an unconfigured pid and for a block left in the legacy
 * contiguous layout, whose growth reallocates and would move every window. */
uint64_t warp_linmem_reserved_bytes(uint32_t pid);

/* Re-point the member aliases of `pages` pages of a link set's main block, from the
 * main-slot kernel address `main_va`, at the frames the main slot maps there now:
 * in every member slot that aliased a page (docs/architecture/41-dynamic-
 * libraries.md, "WARP: One Instance per Module") and in that member's published
 * ring-3 window. A page the main slot no longer maps is unmapped from both; a page
 * is mapped writable only when `writable` is non-zero. Every change of a main-slot
 * frame under a live block calls this, so a library sees what the main module
 * sees. A member alias holds a frame reference of its own (linmem_slot_alias), so
 * one left behind keeps its old frame allocated rather than reaching it after the
 * allocator hands it out again (#694); the reference moves to the new frame here,
 * and the old one is dropped once the member's ring-3 window no longer maps it.
 * A no-op outside a link set's main block, and for member pages not aliased yet,
 * which member growth aliases from the main slot's frames of the time. */
void warp_linmem_members_follow(uint64_t main_va, uint64_t pages, int writable);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif
