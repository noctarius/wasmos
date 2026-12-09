/* xfer_map_alias - does a guest's xfer-buffer mapping alias the buffer's frames?
 *
 * `xfer_buffer_map` overlays an owned buffer's backing into linear memory and
 * promises the bytes are "directly addressable at that offset". Whether that
 * holds for a guest depends on the runtime's linear-memory model, and the two
 * models differ: under WARP the guest's linear memory IS the mapped frames,
 * while the wasm3 interpreter reads and writes linear memory through its own
 * kernel-side buffer, so a mapping that only rewrote the process page tables
 * would be invisible to it.
 *
 * Every graphics client depends on that promise: a surface is rendered through
 * this mapping and read by the compositor through its borrow, with no
 * write-back call between the two. This pins it as a fact rather than an
 * assumption. Nothing here races or depends on timing: the mapping either
 * aliases or it does not, and one comparison settles it.
 *
 * Both directions are checked, because the migration needs both:
 *   guest -> frames  write a pattern THROUGH the mapping, then read it back with
 *                    wasmos_xfer_buffer_read, which reaches the frames through
 *                    the kernel rather than through linear memory.
 *   frames -> guest  write a second pattern with wasmos_xfer_buffer_write, then
 *                    read it back THROUGH the mapping.
 *
 * A failure of the first direction is what would make a compositor see stale
 * pixels; a failure of the second would make an app see stale input. Each
 * reports its own marker so a log says which half broke.
 */
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "wasmos/api.h"
#include "wasmos_driver_abi.h"

#define PROBE_BYTES 256

/* Distinct, non-zero, and not each other's shift: a mapping that aliases nothing
 * reads back as zeros, and a half-written one does not match either pattern. */
#define PATTERN_GUEST 0xA5
#define PATTERN_KERNEL 0x5C

static void fill(uint8_t* p, uint8_t byte, int32_t len) {
    for (int32_t i = 0; i < len; ++i) {
        p[i] = byte;
    }
}

static int all_equal(const uint8_t* p, uint8_t byte, int32_t len) {
    for (int32_t i = 0; i < len; ++i) {
        if (p[i] != byte) {
            return 0;
        }
    }
    return 1;
}

/* Heap blocks allocated while a mapping is live, and how far they may climb. */
#define HEAP_STEP 65536
#define HEAP_STEPS_MAX 128

/* The heap allocated past a live mapping must never hand out the mapping's
 * pages. The kernel commits linear memory up to a window's end when it places
 * one (above the memory committed so far), so the heap's next memory.grow
 * returns pages ABOVE the window, and an allocator that assumes its pages
 * continue where its own last ones ended walks straight through it.
 *
 * Regression: 2026-11-30-heap-grows-through-overlay -- libc's malloc kept its
 * own limit and bumped its cursor linearly, so a block allocated after a
 * surface was mapped shared pages with the surface. Doom's 32 MiB zone did:
 * every frame copied into the surface overwrote zone metadata, and the engine
 * trapped out of bounds one frame after it started. */
static void check_heap_skips_mapping(uint8_t* mapped, int32_t off) {
    const uint32_t lo = (uint32_t)off;
    const uint32_t hi = lo + PROBE_BYTES;
    fill(mapped, PATTERN_GUEST, PROBE_BYTES);
    for (int32_t i = 0; i < HEAP_STEPS_MAX; ++i) {
        uint8_t* block = (uint8_t*)malloc(HEAP_STEP);
        if (!block) {
            printf("[test] xfer map heap exhausted below the mapping\n");
            return;
        }
        uint32_t at = addr_cast(uint32_t, block);
        if (at < hi && at + HEAP_STEP > lo) {
            printf("[test] xfer map heap OVERLAPS mapping block=%x map=%x\n",
                   (unsigned)at,
                   (unsigned)lo);
            return;
        }
        fill(block, 0x11, HEAP_STEP);
        if (at > hi) {
            if (all_equal(mapped, PATTERN_GUEST, PROBE_BYTES)) {
                printf("[test] xfer map heap skips mapping ok\n");
            } else {
                printf("[test] xfer map heap CLOBBERED mapping\n");
            }
            return;
        }
    }
    printf("[test] xfer map heap never passed the mapping\n");
}

/* After an unmap the window is ordinary linear memory again: a write through
 * the old pointer lands in the guest's own pages and never reaches the
 * buffer's frames. Expects the buffer to hold PATTERN_GUEST on entry.
 *
 * Regression: #141 -- xfer_buffer_unmap left the window mapped on both
 * runtimes (wasm3 only dropped its tracking entry; WARP restored its kernel
 * alias but not the ring-3 alias the guest runs against), so the guest kept
 * writing into a buffer it had unmapped; after a release those frames are
 * recycled, and the write lands in whatever owns them next. */
#define PATTERN_AFTER_UNMAP 0x77

static void check_unmap_detaches(int32_t bid, uint8_t* mapped) {
    uint8_t seen[PROBE_BYTES];
    int32_t rc = wasmos_xfer_buffer_unmap(bid);
    if (rc != 0) {
        printf("[test] xfer unmap failed rc=%d\n", (int)rc);
        return;
    }
    fill(mapped, PATTERN_AFTER_UNMAP, PROBE_BYTES);
    fill(seen, 0, PROBE_BYTES);
    rc = wasmos_xfer_buffer_read(bid, seen, PROBE_BYTES, 0);
    if (rc != 0) {
        printf("[test] xfer unmap read failed rc=%d\n", (int)rc);
    } else if (all_equal(seen, PATTERN_GUEST, PROBE_BYTES)) {
        putsn("[test] xfer unmap detaches ok\n", 30);
    } else {
        printf("[test] xfer unmap LEAKS first=%02x\n", (unsigned)seen[0]);
    }
}

/* Releasing a buffer that is still mapped detaches the window first: afterwards
 * the window shows neither the released buffer's bytes nor those of the next
 * buffer acquired, which may be handed the same frames.
 *
 * Regression: #440 -- release tore the object down but not the window. On
 * wasm3 the map holds no frame reference, so the frames went back to the
 * allocator while the guest still reached them; on WARP the window kept
 * aliasing the released buffer until the process exited. */
#define PATTERN_RELEASED 0x3C
#define PATTERN_NEXT_OWNER 0xE1

static void check_release_detaches(void) {
    int32_t bid = wasmos_xfer_buffer_acquire(PROBE_BYTES);
    if (bid <= 0) {
        printf("[test] xfer release acquire failed rc=%d\n", (int)bid);
        return;
    }
    int32_t off = wasmos_xfer_buffer_map(bid);
    if (off < 0) {
        printf("[test] xfer release map failed rc=%d\n", (int)off);
        (void)wasmos_xfer_buffer_release(bid);
        return;
    }
    uint8_t* mapped = addr_cast(uint8_t*, off);
    fill(mapped, PATTERN_RELEASED, PROBE_BYTES);
    int32_t rc = wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        printf("[test] xfer release failed rc=%d\n", (int)rc);
        return;
    }
    int32_t next = wasmos_xfer_buffer_acquire(PROBE_BYTES);
    if (next > 0) {
        uint8_t src[PROBE_BYTES];
        fill(src, PATTERN_NEXT_OWNER, PROBE_BYTES);
        (void)wasmos_xfer_buffer_write(next, src, PROBE_BYTES, 0);
    }
    if (all_equal(mapped, PATTERN_RELEASED, PROBE_BYTES)) {
        printf("[test] xfer release LEAVES window on the released buffer\n");
    } else if (all_equal(mapped, PATTERN_NEXT_OWNER, PROBE_BYTES)) {
        printf("[test] xfer release LEAVES window on the next owner's frames\n");
    } else {
        putsn("[test] xfer release detaches ok\n", 32);
    }
    if (next > 0) {
        (void)wasmos_xfer_buffer_release(next);
    }
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    int32_t bid = wasmos_xfer_buffer_acquire(PROBE_BYTES);
    if (bid <= 0) {
        printf("[test] xfer map alias acquire failed rc=%d\n", (int)bid);
        return 1;
    }

    int32_t off = wasmos_xfer_buffer_map(bid);
    if (off < 0) {
        printf("[test] xfer map alias map failed rc=%d\n", (int)off);
        (void)wasmos_xfer_buffer_release(bid);
        return 1;
    }
    uint8_t* mapped = addr_cast(uint8_t*, off);

    /* guest -> frames. The read goes through the kernel, so it observes the
     * object's frames rather than whatever linear memory holds. */
    fill(mapped, PATTERN_GUEST, PROBE_BYTES);
    uint8_t seen[PROBE_BYTES];
    fill(seen, 0, PROBE_BYTES);
    int32_t rc = wasmos_xfer_buffer_read(bid, seen, PROBE_BYTES, 0);
    if (rc != 0) {
        printf("[test] xfer map alias read failed rc=%d\n", (int)rc);
    } else if (all_equal(seen, PATTERN_GUEST, PROBE_BYTES)) {
        putsn("[test] xfer map alias guest-to-frames ok\n", 41);
    } else {
        printf("[test] xfer map alias guest-to-frames MISSING first=%02x\n", (unsigned)seen[0]);
    }

    /* frames -> guest. The write goes through the kernel; the mapping must show
     * it without any refresh call. */
    uint8_t src[PROBE_BYTES];
    fill(src, PATTERN_KERNEL, PROBE_BYTES);
    rc = wasmos_xfer_buffer_write(bid, src, PROBE_BYTES, 0);
    if (rc != 0) {
        printf("[test] xfer map alias write failed rc=%d\n", (int)rc);
    } else if (all_equal(mapped, PATTERN_KERNEL, PROBE_BYTES)) {
        putsn("[test] xfer map alias frames-to-guest ok\n", 41);
    } else {
        printf("[test] xfer map alias frames-to-guest MISSING first=%02x\n", (unsigned)mapped[0]);
    }

    /* Range: an offset whose sum with the length leaves the buffer is refused
     * with xfer_buffer.RANGE by both runtimes and both directions. Offset -1 is
     * 0xFFFFFFFF as an unsigned 32-bit value, so a bound computed in 32 bits
     * wraps to len - 1 and passes; the copy then addresses ~4 GiB past the
     * buffer's frames in the kernel's direct map.
     * Regression: 2026-11-29-warp-xfer-offset-wrap -- WARP checked
     * `offset + len` in 32 bits, so a guest read or wrote kernel memory beyond
     * its own transfer buffer. */
    rc = wasmos_xfer_buffer_read(bid, seen, 16, -1);
    if (rc == WASMOS_ERR_XFER_BUFFER_RANGE) {
        putsn("[test] xfer range read refused\n", 31);
    } else {
        printf("[test] xfer range read ACCEPTED rc=%d\n", (int)rc);
    }
    rc = wasmos_xfer_buffer_write(bid, src, 16, -1);
    if (rc == WASMOS_ERR_XFER_BUFFER_RANGE) {
        putsn("[test] xfer range write refused\n", 32);
    } else {
        printf("[test] xfer range write ACCEPTED rc=%d\n", (int)rc);
    }

    /* A call that is wrong twice over -- a buffer id no one holds AND offset -1
     * -- reports the buffer, because both runtimes check the buffer before the
     * range. The generated error contract must not depend on the runtime.
     * Regression: 2026-11-29-xfer-check-order -- wasm3 refused the offset
     * before looking the buffer up and returned xfer_buffer.RANGE where WARP
     * returned NOT_FOUND. */
    rc = wasmos_xfer_buffer_read(0x7FFFFFF0, seen, 16, -1);
    if (rc == WASMOS_ERR_XFER_BUFFER_NOT_FOUND) {
        putsn("[test] xfer range unknown buffer not found\n", 43);
    } else {
        printf("[test] xfer range unknown buffer rc=%d\n", (int)rc);
    }

    check_heap_skips_mapping(mapped, off);

    check_unmap_detaches(bid, mapped);

    (void)wasmos_xfer_buffer_release(bid);

    check_release_detaches();

    putsn("[test] xfer map alias done\n", 27);
    return 0;
}
