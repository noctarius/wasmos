/* test_warp_link_overlay.cpp - the WARP linear-memory window table
 * (src/kernel/warp/link_overlay.cpp).
 *
 * Regression: #1084 -- a WASM window revoked under its holder had its entry
 * freed at once, so the overlap check stopped counting its range and the
 * holder's next window could be placed over an offset it still held. A revoked
 * window keeps its entry; the cases below pin what that entry does: it blocks
 * placements over its range for its own process only, is found by its
 * window's identity in the revoked state, and does not outlive its process --
 * wasm_xfer_windows_release_pid frees it, which the entry's phys_base (0 once
 * revoked) cannot be the test for.
 *
 * Windows are recorded the way link.cpp's warp_xfer_window_map records them;
 * the page work of placing and detaching them is link.cpp's and is not under
 * test here. */

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "test_shuffle.h"

extern "C" {
#include "process.h"
}

#include "warp/link_overlay.h"

#define PAGE 0x1000u

static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::abort();
    }
}

/* Pids are never reused, and the table is shared by every case: each case
 * takes fresh ones. */
static uint32_t g_next_pid = 1000u;
static uint32_t fresh_pid(void) {
    return g_next_pid++;
}

/* A live borrow window of `pid` over borrow_id at [offset, offset+size). */
static WarpOverlayMap* map_borrow(uint32_t pid, uint32_t borrow_id, uint32_t offset,
                                  uint32_t size) {
    WarpOverlayMap* tracked = warp_overlay_map_reserve(pid);
    check(tracked != nullptr, "reserve an entry");
    ksync_spinlock_lock(&g_overlay_lock);
    tracked->overlay_id = WARP_XFER_BORROW_TAG;
    tracked->offset = offset;
    tracked->size = size;
    tracked->context_id = pid + 1u;
    tracked->buffer_id = borrow_id + 7u;
    tracked->borrow_id = borrow_id;
    tracked->pages = size / PAGE;
    tracked->writable = 1u;
    tracked->phys_base = 0x200000ull + (uint64_t)offset;
    ksync_spinlock_unlock(&g_overlay_lock);
    return tracked;
}

static void revoke(WarpOverlayMap* slot) {
    ksync_spinlock_lock(&g_overlay_lock);
    warp_xfer_window_mark_revoked_locked(slot);
    ksync_spinlock_unlock(&g_overlay_lock);
}

static void test_a_revoked_window_keeps_its_range(void) {
    const uint32_t pid = fresh_pid();
    const uint32_t off = 0x400000u, size = 16u * PAGE;
    WarpOverlayMap* w = map_borrow(pid, 11u, off, size);
    revoke(w);
    check(warp_overlay_map_overlaps(pid, off, size) != 0, "the revoked range is reserved");
    check(warp_overlay_map_overlaps(pid, off + size - PAGE, PAGE) != 0,
          "the revoked range's last page is reserved");
    check(warp_overlay_map_overlaps(pid, off + size, size) == 0,
          "the range past the revoked window is free");
    check(warp_overlay_map_overlaps(fresh_pid(), off, size) == 0,
          "another process's range at the same offset is free");
    WarpOverlayMap found;
    check(warp_xfer_window_find(pid, 0u, 11u, &found), "the revoked window is found");
    check(found.revoked == 1u && found.phys_base == 0u && found.offset == off && found.size == size,
          "the revoked window holds its range and no frames");
    warp_overlay_map_release_pid(pid);
}

static void test_a_live_window_is_not_revoked(void) {
    const uint32_t pid = fresh_pid();
    (void)map_borrow(pid, 12u, 0x400000u, PAGE);
    WarpOverlayMap found;
    check(warp_xfer_window_find(pid, 0u, 12u, &found), "the live window is found");
    check(found.revoked == 0u && found.phys_base != 0u, "the live window holds its frames");
    warp_overlay_map_release_pid(pid);
}

/* N processes each exit holding a revoked window. */
static void test_revoked_windows_do_not_outlive_their_process(void) {
    enum { N = 200 };
    static uint32_t pids[N];
    static WarpOverlayMap* entries[N];
    const uint32_t off = 0x400000u, size = 4u * PAGE;
    for (int i = 0; i < N; ++i) {
        pids[i] = fresh_pid();
        entries[i] = map_borrow(pids[i], 100u + (uint32_t)i, off, size);
        revoke(entries[i]);
        wasm_xfer_windows_release_pid(pids[i]);
        WarpOverlayMap found;
        check(!warp_xfer_window_find(pids[i], 0u, 100u + (uint32_t)i, &found),
              "no window of an exited process is found");
        check(warp_overlay_map_overlaps(pids[i], off, size) == 0,
              "no range of an exited process stays reserved");
    }
    /* Every entry was given back: a reservation takes a free entry before the
     * table grows, so held reservations reach every one of them. SLACK covers
     * the entries other cases freed, a handful each. */
    enum { SLACK = 32 };
    static WarpOverlayMap* held[N + SLACK];
    for (int i = 0; i < N + SLACK; ++i) {
        held[i] = warp_overlay_map_reserve(fresh_pid());
        check(held[i] != nullptr, "reserve after the exits");
    }
    for (int j = 0; j < N; ++j) {
        bool reused = false;
        for (int i = 0; i < N + SLACK && !reused; ++i)
            reused = held[i] == entries[j];
        check(reused, "a released entry is reused");
    }
    for (int i = 0; i < N + SLACK; ++i)
        warp_overlay_map_cancel(held[i]);
}

/* wasm_xfer_windows_release_pid forgets xfer windows, live and revoked; the
 * process's region and block windows are left to warp_overlay_map_release_pid. */
static void test_xfer_release_leaves_region_windows(void) {
    const uint32_t pid = fresh_pid();
    const uint32_t region_off = 0x800000u;
    WarpOverlayMap* region = warp_overlay_map_reserve(pid);
    check(region != nullptr, "reserve a region entry");
    warp_overlay_map_set(region, region_off | 0x80000000u, region_off, 2u * PAGE);
    (void)map_borrow(pid, 13u, 0x400000u, PAGE);
    revoke(map_borrow(pid, 14u, 0x500000u, PAGE));
    wasm_xfer_windows_release_pid(pid);
    WarpOverlayMap found;
    check(!warp_xfer_window_find(pid, 0u, 13u, &found), "the live xfer window is forgotten");
    check(!warp_xfer_window_find(pid, 0u, 14u, &found), "the revoked xfer window is forgotten");
    check(warp_overlay_map_overlaps(pid, region_off, PAGE) != 0, "the region window stays");
    warp_overlay_map_release_pid(pid);
    check(warp_overlay_map_overlaps(pid, region_off, PAGE) == 0,
          "the reap drops the region window");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_revoked_window_keeps_its_range),
        WASMOS_TEST_CASE(test_a_live_window_is_not_revoked),
        WASMOS_TEST_CASE(test_revoked_windows_do_not_outlive_their_process),
        WASMOS_TEST_CASE(test_xfer_release_leaves_region_windows),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    std::printf("test_warp_link_overlay: ok\n");
    return 0;
}
