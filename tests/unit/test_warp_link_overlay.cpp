/* test_warp_link_overlay.cpp - the WARP linear-memory window table
 * (src/kernel/warp/link_overlay.cpp).
 *
 * Regression: #1084 -- a WASM window revoked under its holder had its entry
 * freed at once, so the overlap check stopped counting its range and the
 * holder's next window could be placed over an offset it still held. A revoked
 * window keeps its entry; the cases below pin what that entry does: the revoke
 * hook leaves it reserved over its range, for its own process only, and found
 * as revoked; unmap frees it; the re-check after a placement frees a window a
 * revoke took while it was being placed; and it does not outlive its process
 * -- wasm_xfer_windows_release_pid frees it, which the entry's phys_base (0
 * once revoked) cannot be the test for.
 *
 * Windows are recorded the way link.cpp's warp_xfer_window_map records them.
 * The revoke runs through the real hook (wasm_xfer_windows_revoked); the two
 * things it consults outside the table are stubbed: the registry's authority
 * check (xfer_buffer_cpu_authorized), which a case revokes per buffer, and
 * link.cpp's page work (warp_xfer_window_detach_pages_locked), which counts
 * its calls. */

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

/* --- stubs ------------------------------------------------------------- */

/* Buffers whose authority has ended; ids are never reused, so neither are
 * these. */
static uint32_t g_revoked_buffers[512];
static uint32_t g_revoked_count;
static uint32_t g_detach_calls;

static void revoke_buffer(uint32_t buffer_id) {
    check(g_revoked_count < sizeof(g_revoked_buffers) / sizeof(g_revoked_buffers[0]),
          "revoked-buffer table has room");
    g_revoked_buffers[g_revoked_count++] = buffer_id;
}

extern "C" int xfer_buffer_cpu_authorized(uint32_t buffer_id, uint32_t borrow_id,
                                          uint32_t owner_epoch, uint32_t context_id) {
    (void)borrow_id;
    (void)owner_epoch;
    (void)context_id;
    for (uint32_t i = 0; i < g_revoked_count; ++i)
        if (g_revoked_buffers[i] == buffer_id)
            return 0;
    return 1;
}

int warp_xfer_window_detach_pages_locked(const WarpOverlayMap* slot) {
    check(slot->valid && slot->phys_base != 0, "only a live window's pages are detached");
    ++g_detach_calls;
    return 0;
}

extern "C" void klog_write(const char* s) {
    (void)s;
}

extern "C" void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

/* --- helpers ----------------------------------------------------------- */

/* Pids and buffer ids are never reused, and the table is shared by every case:
 * each case takes fresh ones. */
static uint32_t g_next_pid = 1000u;
static uint32_t g_next_buffer = 5000u;
static uint32_t fresh_pid(void) {
    return g_next_pid++;
}
static uint32_t fresh_buffer(void) {
    return g_next_buffer++;
}

/* A live window of `pid` at [offset, offset+size): over buffer_id as its owner
 * (borrow_id 0), or as the borrower of borrow_id. */
static void map_window(uint32_t pid, uint32_t buffer_id, uint32_t borrow_id, uint32_t offset,
                       uint32_t size) {
    WarpOverlayMap* tracked = warp_overlay_map_reserve(pid);
    check(tracked != nullptr, "reserve an entry");
    ksync_spinlock_lock(&g_overlay_lock);
    tracked->overlay_id = borrow_id != 0 ? WARP_XFER_BORROW_TAG : WARP_XFER_OWNER_TAG;
    tracked->offset = offset;
    tracked->size = size;
    tracked->context_id = pid + 1u;
    tracked->buffer_id = buffer_id;
    tracked->borrow_id = borrow_id;
    tracked->pages = size / PAGE;
    tracked->writable = 1u;
    tracked->phys_base = 0x200000ull + (uint64_t)offset;
    ksync_spinlock_unlock(&g_overlay_lock);
}

/* --- cases ------------------------------------------------------------- */

static void test_a_revoke_keeps_the_windows_range(void) {
    const uint32_t pid = fresh_pid(), buffer = fresh_buffer(), other = fresh_buffer();
    const uint32_t off = 0x400000u, size = 16u * PAGE;
    map_window(pid, buffer, 11u, off, size);
    map_window(pid, other, 0u, off + size, PAGE);
    const uint32_t detached = g_detach_calls;
    revoke_buffer(buffer);
    wasm_xfer_windows_revoked(buffer);
    check(g_detach_calls == detached + 1u, "the revoke detached the window's pages once");
    check(warp_overlay_map_overlaps(pid, off, size) != 0, "the revoked range is reserved");
    check(warp_overlay_map_overlaps(pid, off + size - PAGE, PAGE) != 0,
          "the revoked range's last page is reserved");
    check(warp_overlay_map_overlaps(fresh_pid(), off, size) == 0,
          "another process's range at the same offset is free");
    WarpOverlayMap found;
    check(warp_xfer_window_find(pid, 0u, 11u, &found), "the revoked window is found");
    check(found.revoked == 1u && found.phys_base == 0u && found.offset == off && found.size == size,
          "the revoked window holds its range and no frames");
    check(warp_xfer_window_find(pid, other, 0u, &found) && !found.revoked && found.phys_base != 0,
          "a window over a buffer still authorized stays live");
    /* Every object: a revoked window is not detached a second time. */
    wasm_xfer_windows_revoked(0u);
    check(g_detach_calls == detached + 1u, "a revoked window is not detached again");
    warp_overlay_map_release_pid(pid);
}

static void test_b_unmap_frees_a_revoked_window_without_page_work(void) {
    const uint32_t pid = fresh_pid(), buffer = fresh_buffer();
    const uint32_t off = 0x400000u, size = 4u * PAGE;
    map_window(pid, buffer, 12u, off, size);
    revoke_buffer(buffer);
    wasm_xfer_windows_revoked(buffer);
    const uint32_t detached = g_detach_calls;
    check(warp_xfer_window_unmap(pid, 0u, 12u) == 0u, "the unmap succeeds");
    check(g_detach_calls == detached, "a revoked window has no pages left to detach");
    WarpOverlayMap found;
    check(!warp_xfer_window_find(pid, 0u, 12u, &found), "the unmapped window is gone");
    check(warp_overlay_map_overlaps(pid, off, size) == 0, "its range is free again");
}

static void test_c_unmap_detaches_and_frees_a_live_window(void) {
    const uint32_t pid = fresh_pid(), buffer = fresh_buffer();
    const uint32_t off = 0x400000u, size = 4u * PAGE;
    map_window(pid, buffer, 0u, off, size);
    const uint32_t detached = g_detach_calls;
    check(warp_xfer_window_unmap(pid, buffer, 0u) == 0u, "the unmap succeeds");
    check(g_detach_calls == detached + 1u, "the live window's pages were detached");
    check(warp_overlay_map_overlaps(pid, off, size) == 0, "its range is free again");
}

/* The re-check warp_xfer_window_map runs once a window is recorded. */
static void test_d_the_recheck_frees_a_window_revoked_during_placement(void) {
    const uint32_t pid = fresh_pid(), kept = fresh_buffer(), lost = fresh_buffer();
    const uint32_t off = 0x400000u, size = 4u * PAGE;
    map_window(pid, kept, 0u, off, size);
    check(warp_xfer_window_confirm(pid, kept, 0u), "an authorized window is confirmed");
    WarpOverlayMap found;
    check(warp_xfer_window_find(pid, kept, 0u, &found) && !found.revoked,
          "the confirmed window stays live");

    /* The authority ended while the window was being placed: the revoke that
     * ran then found nothing recorded. */
    revoke_buffer(lost);
    map_window(pid, lost, 13u, off + size, size);
    check(!warp_xfer_window_confirm(pid, lost, 13u), "a window revoked in placement is refused");
    check(!warp_xfer_window_find(pid, 0u, 13u, &found), "and its entry is freed");
    check(warp_overlay_map_overlaps(pid, off + size, size) == 0,
          "so no range stays reserved for an offset the guest never learned");
    warp_overlay_map_release_pid(pid);
}

/* N processes each exit holding a window the revoke hook revoked. */
static void test_e_revoked_windows_do_not_outlive_their_process(void) {
    enum { N = 200 };
    static uint32_t pids[N];
    static WarpOverlayMap* entries[N];
    const uint32_t off = 0x400000u, size = 4u * PAGE;
    for (int i = 0; i < N; ++i) {
        const uint32_t buffer = fresh_buffer(), borrow = 100u + (uint32_t)i;
        pids[i] = fresh_pid();
        map_window(pids[i], buffer, borrow, off, size);
        WarpOverlayMap found;
        ksync_spinlock_lock(&g_overlay_lock);
        list_iter_t it;
        for (WarpOverlayMap* s = warp_overlay_first(&it); s; s = warp_overlay_next(&it))
            if (warp_xfer_window_is(s, pids[i], 0u, borrow))
                entries[i] = s;
        ksync_spinlock_unlock(&g_overlay_lock);
        revoke_buffer(buffer);
        wasm_xfer_windows_revoked(buffer);
        check(warp_xfer_window_find(pids[i], 0u, borrow, &found) && found.revoked,
              "the window is revoked before the exit");
        wasm_xfer_windows_release_pid(pids[i]);
        check(!warp_xfer_window_find(pids[i], 0u, borrow, &found),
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
static void test_f_xfer_release_leaves_region_windows(void) {
    const uint32_t pid = fresh_pid(), live = fresh_buffer(), gone = fresh_buffer();
    const uint32_t region_off = 0x800000u;
    WarpOverlayMap* region = warp_overlay_map_reserve(pid);
    check(region != nullptr, "reserve a region entry");
    warp_overlay_map_set(region, region_off | 0x80000000u, region_off, 2u * PAGE);
    map_window(pid, live, 14u, 0x400000u, PAGE);
    map_window(pid, gone, 15u, 0x500000u, PAGE);
    revoke_buffer(gone);
    wasm_xfer_windows_revoked(gone);
    wasm_xfer_windows_release_pid(pid);
    WarpOverlayMap found;
    check(!warp_xfer_window_find(pid, 0u, 14u, &found), "the live xfer window is forgotten");
    check(!warp_xfer_window_find(pid, 0u, 15u, &found), "the revoked xfer window is forgotten");
    check(warp_overlay_map_overlaps(pid, region_off, PAGE) != 0, "the region window stays");
    warp_overlay_map_release_pid(pid);
    check(warp_overlay_map_overlaps(pid, region_off, PAGE) == 0,
          "the reap drops the region window");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_revoke_keeps_the_windows_range),
        WASMOS_TEST_CASE(test_b_unmap_frees_a_revoked_window_without_page_work),
        WASMOS_TEST_CASE(test_c_unmap_detaches_and_frees_a_live_window),
        WASMOS_TEST_CASE(test_d_the_recheck_frees_a_window_revoked_during_placement),
        WASMOS_TEST_CASE(test_e_revoked_windows_do_not_outlive_their_process),
        WASMOS_TEST_CASE(test_f_xfer_release_leaves_region_windows),
    };
    (void)wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    std::printf("test_warp_link_overlay: ok\n");
    return 0;
}
