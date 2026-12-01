/* device_window.h - kernel mappings of device register windows.
 *
 * A memory-mapped register window a driver is granted (WASMOS_REGION_GRANT_MMIO)
 * is reached through a kernel VA: the io_region_* host calls run in the kernel
 * and touch the register on the driver's behalf, so the driver never holds a
 * mapping of its own. This module owns those kernel mappings. */
#ifndef WASMOS_DEVICE_WINDOW_H
#define WASMOS_DEVICE_WINDOW_H

#include <stdint.h>

/* Device windows mapped at once, and the largest one mapped. A window is a few
 * registers or a few pages of them; anything larger is a frame buffer or a
 * memory aperture, which this does not serve. */
#define DEVICE_WINDOW_LIMIT 64u
#define DEVICE_WINDOW_MAX_BYTES (2ULL * 1024ULL * 1024ULL)

/* Map [phys, phys + length) uncached (MEM_REGION_FLAG_DEVICE), supervisor-only,
 * into the kernel's device-window span, store the VA of `phys` in *out_kva and
 * take one reference to the window. phys and length must be page-aligned,
 * length non-zero and at most DEVICE_WINDOW_MAX_BYTES, and the range must not
 * overlap system RAM (pfa_range_overlaps_ram), so a grant cannot turn into a
 * window onto kernel memory.
 *
 * A range inside a live window is answered with that window's mapping and adds
 * a reference to it. A new window takes the lowest free VA span, which may be
 * one a released window held. Safe to call from any CPU.
 *
 * Returns 0, or -1 for a range that breaks the rules above, DEVICE_WINDOW_LIMIT
 * live windows or no free span, or a failed page-table update (in which case
 * nothing of the new window stays mapped). This is an in-kernel helper; the
 * process manager turns a failure into a refused spawn. */
int device_window_map(uint64_t phys, uint64_t length, uint64_t* out_kva);

/* Drop one reference to the window containing kva (any address device_window_map
 * returned). The last reference unmaps the window and invalidates it on every
 * CPU (paging_invalidate_range_all) before its entry and VA span are reused, so
 * no CPU reaches the device through the span afterwards. The holder must have
 * finished with the mapping: a kva outside every live window is ignored. Safe to
 * call from any CPU, with spinlocks held. */
void device_window_release(uint64_t kva);

#endif
