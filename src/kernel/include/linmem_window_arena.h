/* linmem_window_arena.h - the linear memory a process's runtime raised the
 * formal size over to place pinned windows.
 *
 * A pinned window (an xfer-buffer overlay, a block-buffer window, a mapped
 * region) is placed in a WASM process's linear memory where the guest's own
 * allocator never reaches: the guest gets memory only from memory.grow, which
 * returns pages above the formal size at the time of the grow. A runtime that
 * places a window above the formal size and raises the formal size over it
 * therefore creates a range no grow will ever hand out -- the process's window
 * arena. A window unmapped there leaves a gap that only windows can use, and
 * the next placement reuses it before raising the formal size again
 * (docs/architecture/06-memory-management.md, "Pinned VA Arena").
 *
 * This module records the arena, per pid; both runtimes use it
 * (warp_linmem_place_phys, wasm_linmem_place_overlay). Which offsets in it are
 * free is the runtime's question: it tracks its live windows and decides
 * alignment, so it answers through the accept callback.
 *
 * All calls are safe from any CPU. linmem_arena_find holds the module's lock
 * while it calls `accept`, so `accept` may take only locks that are never held
 * while calling into this module (the runtimes' overlay-table locks qualify). */
#ifndef WASMOS_LINMEM_WINDOW_ARENA_H
#define WASMOS_LINMEM_WINDOW_ARENA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Whether a window of the size being placed may go at `offset`: no live window
 * overlaps it and the runtime can map it there. */
typedef int (*linmem_arena_accept_fn)(void* user, uint32_t offset);

/* Record [start, end) as part of `pid`'s arena, merging it with ranges it
 * touches or overlaps. Returns 0, or -1 for an empty range or when memory runs
 * out (the range is then not recorded and is never reused: it stays committed
 * but the process loses nothing it had). */
int linmem_arena_add(uint32_t pid, uint32_t start, uint32_t end);

/* The lowest offset in `pid`'s arena at which a window of `size` bytes fits
 * inside one range and `accept` agrees, among the offsets with
 * (offset + bias) a multiple of `step` -- the offsets whose host address is
 * step-aligned when the linear-memory base sits `bias` bytes past a step
 * boundary. Returns 0 and stores it in *out, or -1 when none does. */
int linmem_arena_find(uint32_t pid, uint32_t size, uint32_t step, uint32_t bias,
                      linmem_arena_accept_fn accept, void* user, uint32_t* out);

/* Forget `pid`'s arena. Called when the process is reaped. */
void linmem_arena_release_pid(uint32_t pid);

#ifdef __cplusplus
}
#endif

#endif
