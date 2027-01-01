/* Host unit test for the xfer-buffer object registry (kernel xfer_buffer.c),
 * linked against host stand-ins for the frame allocator, the framebuffer and
 * the kernel spinlock. The registry is a process-wide singleton that no case
 * resets, so each case releases the objects and borrows it created; context ids
 * are arbitrary and only ever compared for equality. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos_driver_abi.h"
#include "xfer_buffer.h"

/* Suite-wide tally, threaded through every case. Counts individual checks, not
 * cases: `failed` is the number of failing assertions across the whole run. */
typedef struct {
    uint32_t passed;
    uint32_t failed;
} test_stats_t;

/* Count-and-continue assertion: tallies the outcome and prints one
 * [pass]/[fail] line naming the check, then returns either way. A failing check
 * does not abort its case, so the checks after it run against whatever state
 * the failure left behind. `condition` is a plain truth value, and the polarity
 * differs per API under test: the registry entry points return 0 on success and
 * nonzero on failure, while xfer_buffer_can_access/xfer_buffer_same_object are
 * predicates returning 1 for yes. Each call site spells out which it means. */
static void check(test_stats_t* stats, int condition, const char* name) {
    if (condition) {
        stats->passed++;
        printf("[pass] %s\n", name);
    } else {
        stats->failed++;
        printf("[fail] %s\n", name);
    }
}

/* Regression: 2026-11-29-warp-xfer-offset-wrap -- WARP bounded a guest copy
 * with `offset + len` in 32 bits, so offset -1 (0xFFFFFFFF) wrapped to len - 1,
 * passed, and the kernel read or wrote ~4 GiB past the buffer's frames. The
 * shared check takes the guest's i32 arguments as passed. */
static void test_copy_range_contract(test_stats_t* stats) {
    check(stats, xfer_buffer_check_copy_range(0, 16, 4096) == WASMOS_ERR_NONE, "range: inside");
    check(stats,
          xfer_buffer_check_copy_range(4080, 16, 4096) == WASMOS_ERR_NONE,
          "range: ending exactly at the size");
    check(stats,
          xfer_buffer_check_copy_range(4096, 0, 4096) == WASMOS_ERR_NONE,
          "range: empty at the end");
    check(stats,
          xfer_buffer_check_copy_range(4081, 16, 4096) == WASMOS_ERR_XFER_BUFFER_RANGE,
          "range: one byte past the size");
    check(stats,
          xfer_buffer_check_copy_range(-1, 16, 4096) == WASMOS_ERR_XFER_BUFFER_RANGE,
          "range: offset -1 does not wrap");
    check(stats,
          xfer_buffer_check_copy_range((int32_t)0xFFFFFFF0u, 16, 4096) ==
              WASMOS_ERR_XFER_BUFFER_RANGE,
          "range: offset whose 32-bit sum with len is 0");
    check(stats,
          xfer_buffer_check_copy_range(INT32_MAX, INT32_MAX, 4096) == WASMOS_ERR_XFER_BUFFER_RANGE,
          "range: largest positive offset and length");
    check(stats,
          xfer_buffer_check_copy_range(0, -1, 4096) == WASMOS_ERR_XFER_BUFFER_INVALID_SIZE,
          "range: negative length");
}

static void test_acquire_validation(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t owner_two = {0};
    xfer_buffer_owner_t framebuffer_owner = {0};
    uint32_t transfer_size = xfer_buffer_size(BUFFER_KIND_TRANSFER);
    uint32_t framebuffer_size = xfer_buffer_size(BUFFER_KIND_FRAMEBUFFER);

    check(stats, xfer_buffer_acquire(99u, 10u, 1u, &owner) != 0, "acquire rejects invalid kind");
    check(stats, xfer_buffer_acquire(0u, 10u, 1u, &owner) != 0, "acquire rejects kind zero");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 0u, 1u, &owner) != 0,
          "acquire rejects zero owner context");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 10u, 0u, &owner) != 0,
          "acquire rejects zero minimum size");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 10u, 1u, 0) != 0,
          "acquire rejects null out_owner");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 10u, transfer_size + 1u, &owner) == 0,
          "acquire accepts a request above the default transfer size (variable-size)");
    check(stats,
          owner.buffer.size_bytes >= transfer_size + 1u && (owner.buffer.size_bytes % 4096u) == 0u,
          "above-default transfer request is right-sized and page-aligned");
    check(stats, xfer_buffer_release_owned(&owner) == 0, "release above-default transfer object");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 10u, UINT32_MAX, &owner) != 0,
          "acquire rejects absurd transfer minimum size");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 11u, transfer_size, &owner) == 0,
          "acquire accepts exact transfer capacity");
    check(stats,
          owner.buffer.kind == BUFFER_KIND_TRANSFER && owner.owner_context_id == 11u &&
              owner.buffer.size_bytes >= transfer_size,
          "acquire returns owner binding with object descriptor");
    check(stats, owner.buffer.buffer_id != 0u, "acquire returns nonzero buffer id");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 11u, 1u, &owner_two) == 0,
          "acquire allows multiple transfer objects for one owner");
    check(stats,
          owner_two.buffer.buffer_id != owner.buffer.buffer_id,
          "acquire returns distinct object ids for separate objects");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 12u, 1u, &framebuffer_owner) == 0,
          "acquire allows framebuffer object");
    check(stats,
          framebuffer_owner.buffer.kind == BUFFER_KIND_FRAMEBUFFER &&
              framebuffer_owner.buffer.size_bytes == framebuffer_size,
          "framebuffer acquire returns intrinsic framebuffer capacity");
    check(stats,
          xfer_buffer_acquire(
              BUFFER_KIND_FRAMEBUFFER, 13u, framebuffer_size + 1u, &framebuffer_owner) != 0,
          "framebuffer acquire rejects request larger than intrinsic capacity");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "acquire validation cleanup releases first transfer object");
    check(stats,
          xfer_buffer_release_owned(&owner_two) == 0,
          "acquire validation cleanup releases second transfer object");
    check(stats,
          xfer_buffer_release_owned(&framebuffer_owner) == 0,
          "acquire validation cleanup releases framebuffer object");
}

static void test_get_owned_and_release_owned_validation(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t fetched = {0};
    xfer_buffer_owner_t forged = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 20u, 128u, &owner) == 0,
          "setup owner object for get_owned validation");
    check(stats, xfer_buffer_get_owned(0, 20u, &fetched) != 0, "get_owned rejects null buffer");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 20u, 0) != 0,
          "get_owned rejects null out_owner");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 21u, &fetched) != 0,
          "get_owned rejects non-owner context");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 20u, &fetched) == 0,
          "get_owned returns binding for actual owner");
    check(stats,
          fetched.owner_context_id == 20u && fetched.buffer.buffer_id == owner.buffer.buffer_id &&
              fetched.buffer.kind == owner.buffer.kind &&
              fetched.buffer.size_bytes == owner.buffer.size_bytes,
          "get_owned returns matching owner descriptor");
    fetched.buffer.kind = BUFFER_KIND_FRAMEBUFFER;
    check(stats,
          xfer_buffer_get_owned(&fetched.buffer, 20u, &fetched) != 0,
          "get_owned rejects kind-mismatched descriptor");

    memset(&forged, 0, sizeof(forged));
    forged.buffer = owner.buffer;
    forged.owner_context_id = 21u;
    check(stats, xfer_buffer_release_owned(0) != 0, "release_owned rejects null owner binding");
    check(stats,
          xfer_buffer_release_owned(&forged) != 0,
          "release_owned rejects forged non-owner binding");
    check(
        stats, xfer_buffer_release_owned(&owner) == 0, "release_owned accepts real owner binding");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 20u, &fetched) != 0,
          "released object no longer resolves as owned");
    check(stats,
          xfer_buffer_release_owned(&owner) != 0,
          "release_owned rejects already-released object");
}

static void test_transfer_ownership_lifecycle(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t new_owner = {0};
    xfer_buffer_owner_t third_owner = {0};
    xfer_buffer_owner_t old_owner_fetch = {0};
    xfer_buffer_owner_t framebuffer_owner = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 30u, 64u, &owner) == 0,
          "setup transfer-capable owned object");
    check(stats,
          xfer_buffer_transfer_ownership(0, 31u) != 0,
          "transfer_ownership rejects null owner");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 0u) != 0,
          "transfer_ownership rejects zero new owner");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 30u) != 0,
          "transfer_ownership rejects transfer to same owner");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 31u) == 0,
          "transfer_ownership succeeds for transfer buffer");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 30u, &old_owner_fetch) != 0,
          "old owner cannot retrieve ownership after transfer");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 31u, &new_owner) == 0,
          "new owner can retrieve ownership after transfer");
    check(stats,
          new_owner.owner_context_id == 31u &&
              new_owner.buffer.buffer_id == owner.buffer.buffer_id &&
              new_owner.buffer.kind == owner.buffer.kind &&
              new_owner.buffer.size_bytes == owner.buffer.size_bytes,
          "transfer preserves object identity while changing owner");
    check(stats,
          xfer_buffer_transfer_ownership(&new_owner, 34u) == 0,
          "new owner can transfer ownership onward");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 34u, &third_owner) == 0,
          "third owner can retrieve ownership after chained transfer");
    check(stats,
          xfer_buffer_release_owned(&new_owner) != 0,
          "stale transferred owner binding cannot release object");
    check(stats,
          xfer_buffer_release_owned(&third_owner) == 0,
          "current owner can release transferred object");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 32u, 64u, &framebuffer_owner) == 0,
          "setup framebuffer owned object");
    check(stats,
          xfer_buffer_transfer_ownership(&framebuffer_owner, 33u) != 0,
          "framebuffer ownership transfer is rejected");
    check(stats,
          xfer_buffer_release_owned(&framebuffer_owner) == 0,
          "framebuffer transfer test cleanup releases object");
}

static void test_transfer_rejects_active_borrows(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t new_owner = {0};
    xfer_buffer_borrow_t borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 35u, 64u, &owner) == 0,
          "setup owned object for transfer-with-borrow rejection");
    check(stats,
          xfer_buffer_borrow(&owner, 36u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup active borrow before ownership transfer");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 37u) != 0,
          "transfer_ownership rejects transfer while borrows are active");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 35u, &new_owner) == 0,
          "original owner remains owner after rejected transfer");
    check(stats,
          xfer_buffer_unborrow(&borrow) == 0,
          "active borrow can be removed before ownership transfer");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 37u) == 0,
          "transfer_ownership succeeds once borrows are gone");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 37u, &new_owner) == 0,
          "new owner can retrieve ownership after delayed transfer");
    check(stats,
          xfer_buffer_release_owned(&new_owner) == 0,
          "delayed transfer test cleanup releases object");
}

static void test_borrow_validation_and_owner_access(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_owner_t forged_owner = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 40u, 256u, &owner) == 0,
          "setup owner object for borrow validation");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 40u, BUFFER_BORROW_READ),
          "owner has implicit read access");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 40u, BUFFER_BORROW_WRITE),
          "owner has implicit write access");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 41u, BUFFER_BORROW_READ),
          "unrelated context has no access before borrow");
    check(stats,
          xfer_buffer_borrow(0, 41u, BUFFER_BORROW_READ, &borrow) != 0,
          "borrow rejects null owner binding");
    check(stats,
          xfer_buffer_borrow(&owner, 0u, BUFFER_BORROW_READ, &borrow) != 0,
          "borrow rejects zero borrower context");
    check(stats, xfer_buffer_borrow(&owner, 41u, 0u, &borrow) != 0, "borrow rejects zero flags");
    check(
        stats, xfer_buffer_borrow(&owner, 41u, 0x4u, &borrow) != 0, "borrow rejects invalid flags");
    check(stats,
          xfer_buffer_borrow(&owner, 41u, BUFFER_BORROW_READ, 0) != 0,
          "borrow rejects null out_borrow");
    check(stats,
          xfer_buffer_borrow(&owner, 41u, BUFFER_BORROW_READ, &borrow) == 0,
          "borrow creates read-only borrow handle");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 41u, BUFFER_BORROW_READ),
          "borrower gains requested read access");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 41u, BUFFER_BORROW_WRITE),
          "read-only borrower does not gain write access");
    check(stats,
          xfer_buffer_same_object(&owner.buffer, 41u, 40u),
          "borrow preserves underlying object identity");

    forged_owner.buffer = owner.buffer;
    forged_owner.owner_context_id = 41u;
    check(stats,
          xfer_buffer_release_owned(&forged_owner) != 0,
          "borrower cannot release owned object");
    check(stats, xfer_buffer_unborrow(&borrow) == 0, "borrower can unborrow its borrow handle");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 41u, BUFFER_BORROW_READ),
          "borrower loses access after unborrow");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner can release object once no borrows remain");
}

static void test_framebuffer_borrow_policy(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 50u, 128u, &owner) == 0,
          "setup framebuffer owned object");
    check(stats,
          xfer_buffer_borrow(&owner, 51u, BUFFER_BORROW_WRITE, &borrow) != 0,
          "framebuffer borrow rejects foreign borrower");
    check(stats,
          xfer_buffer_borrow(&owner, 50u, BUFFER_BORROW_WRITE, &borrow) == 0,
          "framebuffer borrow allows local borrower");
    check(stats, xfer_buffer_unborrow(&borrow) == 0, "framebuffer local borrow can be unborrowed");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "framebuffer owner can release local object");
}

static void test_reborrow_rules(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t upstream = {0};
    xfer_buffer_borrow_t downstream = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 60u, 256u, &owner) == 0,
          "setup owner object for reborrow");
    check(stats,
          xfer_buffer_borrow(&owner, 61u, BUFFER_BORROW_READ, &upstream) == 0,
          "setup upstream read-only borrow");
    check(stats,
          xfer_buffer_reborrow(0, 62u, BUFFER_BORROW_READ, &downstream) != 0,
          "reborrow rejects null upstream borrow");
    check(stats,
          xfer_buffer_reborrow(&upstream, 62u, 0u, &downstream) != 0,
          "reborrow rejects zero flags");
    check(stats,
          xfer_buffer_reborrow(&upstream, 62u, BUFFER_BORROW_WRITE, &downstream) != 0,
          "reborrow rejects rights amplification");
    check(stats,
          xfer_buffer_reborrow(&upstream, 62u, BUFFER_BORROW_READ, &downstream) == 0,
          "reborrow creates downstream borrow within upstream rights");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 62u, BUFFER_BORROW_READ),
          "downstream borrower gains reborrowed access");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 62u, BUFFER_BORROW_WRITE),
          "downstream borrower does not gain amplified rights");
    check(stats,
          xfer_buffer_same_object(&owner.buffer, 62u, 60u),
          "reborrow preserves original object identity");
    check(stats,
          xfer_buffer_unborrow(&upstream) == 0,
          "upstream unborrow cascades and revokes downstream reborrow");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 61u, BUFFER_BORROW_READ),
          "upstream borrower loses access after cascade unborrow");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 62u, BUFFER_BORROW_READ),
          "downstream borrower loses access after cascade unborrow");
    check(stats,
          xfer_buffer_unborrow(&downstream) != 0,
          "downstream reborrow handle is stale after cascade unborrow");
    check(stats,
          xfer_buffer_unborrow(&upstream) != 0,
          "upstream handle is stale after cascade unborrow");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner can release object after reborrow chain ends");
}

/* Owner-push: release is a transient teardown — the owner may release while
 * borrows are still active, and doing so cascade-revokes them (and any
 * downstream reborrows). The owner holds the lifecycle, so it need not wait for
 * borrowers to unborrow first. */
static void test_release_owned_cascade_revokes_borrows(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t reborrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 70u, 128u, &owner) == 0,
          "setup owner object for cascade-on-release");
    check(stats,
          xfer_buffer_borrow(&owner, 71u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup active borrow before release");
    check(stats,
          xfer_buffer_reborrow(&borrow, 72u, BUFFER_BORROW_READ, &reborrow) == 0,
          "setup active downstream reborrow before release");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner releases object while borrows are active (transient teardown)");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 71u, BUFFER_BORROW_READ),
          "borrower loses access after release cascade");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 72u, BUFFER_BORROW_READ),
          "downstream reborrower loses access after release cascade");
    check(
        stats, xfer_buffer_unborrow(&borrow) != 0, "borrow handle is stale after release cascade");
    check(stats,
          xfer_buffer_unborrow(&reborrow) != 0,
          "reborrow handle is stale after release cascade");
}

/* Owner-push authority: xfer_buffer_get_lent resolves a borrow id to a binding
 * only for that borrow's grantor (lender) -- the object owner for a top-level
 * borrow, the upstream borrower for a reborrow. Neither the grantee nor an
 * unrelated context can resolve it, which is what keeps a caller-supplied
 * context from reaching xfer_buffer_unborrow with someone else's borrow. */
static void test_unborrow_lender_authority(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t reborrow = {0};
    xfer_buffer_borrow_t resolved = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 80u, 128u, &owner) == 0,
          "setup owner object for lender authority");
    check(stats,
          xfer_buffer_borrow(&owner, 81u, BUFFER_BORROW_READ, &borrow) == 0,
          "owner (80) grants borrow to context 81");
    /* The grantee (81) is NOT the lender of its own borrow. */
    check(stats,
          xfer_buffer_get_lent(borrow.borrow_id, 81u, &resolved) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "grantee cannot resolve-as-lender its own borrow");
    /* An unrelated context is likewise denied. */
    check(stats,
          xfer_buffer_get_lent(borrow.borrow_id, 99u, &resolved) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "unrelated context cannot resolve-as-lender someone else's borrow");
    /* A denied resolve must be a no-op: the borrow is still fully active. */
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 81u, BUFFER_BORROW_READ),
          "borrow survives denied non-lender unborrow attempts");
    /* The owner (80) is the lender of the top-level borrow — it may. */
    check(stats,
          xfer_buffer_get_lent(borrow.borrow_id, 80u, &resolved) == WASMOS_ERR_NONE,
          "owner resolves-as-lender the top-level borrow it granted");
    /* 81 reborrows to 82; 81 is now the lender of the reborrow, the owner is not. */
    check(stats,
          xfer_buffer_reborrow(&borrow, 82u, BUFFER_BORROW_READ, &reborrow) == 0,
          "context 81 reborrows to 82");
    check(stats,
          xfer_buffer_get_lent(reborrow.borrow_id, 80u, &resolved) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "object owner is not the lender of a downstream reborrow");
    check(stats,
          xfer_buffer_get_lent(reborrow.borrow_id, 82u, &resolved) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "reborrow grantee (82) is not its own lender");
    check(stats,
          xfer_buffer_get_lent(reborrow.borrow_id, 81u, &resolved) == WASMOS_ERR_NONE,
          "reborrow lender (81, the reborrowing context) may resolve it");
    /* Lender-authorized unborrow of the reborrow, downstream-only cascade. */
    check(stats, xfer_buffer_unborrow(&resolved) == 0, "reborrow lender unborrows the reborrow");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 82u, BUFFER_BORROW_READ),
          "reborrow grantee loses access after lender unborrow");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 81u, BUFFER_BORROW_READ),
          "upstream borrow survives downstream reborrow unborrow (no up-stack cascade)");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner releases (cascades remaining borrow)");
}

static void test_owner_side_dma_contract(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_dma_mapping_t mapping = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 80u, 256u, &owner) == 0,
          "setup owner object for owner-side DMA");
    check(stats,
          xfer_buffer_dma_map_owned(0, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_owned rejects null owner");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 0u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_owned rejects zero length");
    check(stats,
          xfer_buffer_dma_map_owned(
              &owner, owner.buffer.size_bytes, 1u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_owned rejects out-of-range offset");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) == 0,
          "owner-side DMA map succeeds for valid owned object");
    check(stats,
          mapping.active == 1u && mapping.attached_via_borrow == 0u,
          "owner-side DMA mapping records owner attachment");
    check(stats,
          xfer_buffer_release_owned(&owner) != 0,
          "release_owned rejects owner-side DMA while mapping is active");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 64u) == 0,
          "owner-side DMA sync succeeds for mapped range");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 65u) != 0,
          "owner-side DMA sync rejects out-of-range subrange");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "owner-side DMA unmap succeeds");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 64u) != 0,
          "owner-side DMA sync rejects inactive mapping");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner can release object after owner-side DMA unmap");
}

static void test_borrow_dma_contract(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t read_borrow = {0};
    xfer_buffer_borrow_t write_borrow = {0};
    xfer_buffer_borrow_t rw_borrow = {0};
    xfer_buffer_dma_mapping_t mapping = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 90u, 512u, &owner) == 0,
          "setup owner object for borrow-side DMA");

    check(stats,
          xfer_buffer_borrow(&owner, 91u, BUFFER_BORROW_READ, &read_borrow) == 0,
          "setup read-only borrow for DMA");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) ==
              0,
          "borrow DMA allows TO_DEVICE on read access");
    check(stats,
          xfer_buffer_unborrow(&read_borrow) != 0,
          "borrow cannot unborrow while DMA mapping is active");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "borrow DMA unmap succeeds");
    check(stats, xfer_buffer_unborrow(&read_borrow) == 0, "borrow can unborrow after DMA unmap");

    check(stats,
          xfer_buffer_borrow(&owner, 92u, BUFFER_BORROW_READ, &read_borrow) == 0,
          "setup second read-only borrow for negative DMA direction");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) !=
              0,
          "borrow DMA rejects FROM_DEVICE on read-only access");
    check(stats, xfer_buffer_unborrow(&read_borrow) == 0, "second read-only borrow can unborrow");

    check(stats,
          xfer_buffer_borrow(&owner, 93u, BUFFER_BORROW_WRITE, &write_borrow) == 0,
          "setup write-only borrow for DMA");
    check(stats,
          xfer_buffer_dma_map_borrow(&write_borrow, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) !=
              0,
          "borrow DMA rejects TO_DEVICE on write-only access");
    check(stats,
          xfer_buffer_dma_map_borrow(
              &write_borrow, 0u, 64u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
          "borrow DMA allows FROM_DEVICE on write-only access");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "write-only borrow DMA unmap succeeds");
    check(stats, xfer_buffer_unborrow(&write_borrow) == 0, "write-only borrow can unborrow");

    check(stats,
          xfer_buffer_borrow(&owner, 94u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &rw_borrow) ==
              0,
          "setup read-write borrow for bidirectional DMA");
    check(stats,
          xfer_buffer_dma_map_borrow(&rw_borrow, 32u, 64u, WASMOS_DMA_DIR_BIDIR, &mapping) == 0,
          "borrow DMA allows bidirectional mapping on read-write access");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 64u) == 0,
          "borrow DMA sync succeeds on active mapping");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 65u) != 0,
          "borrow DMA sync rejects out-of-range subrange");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "read-write borrow DMA unmap succeeds");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 94u, BUFFER_BORROW_READ),
          "borrow access remains after DMA unmap");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 94u, BUFFER_BORROW_WRITE),
          "borrow write access remains after DMA unmap");
    check(stats,
          xfer_buffer_unborrow(&rw_borrow) == 0,
          "read-write borrow can unborrow after DMA unmap");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner can release DMA-tested object after all borrows end");
}

static void test_context_teardown_contract(test_stats_t* stats) {
    xfer_buffer_owner_t owner_a = {0};
    xfer_buffer_owner_t owner_b = {0};
    xfer_buffer_borrow_t borrow_a = {0};
    xfer_buffer_borrow_t borrow_b = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 100u, 128u, &owner_a) == 0,
          "setup owner A for context teardown");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 101u, 128u, &owner_b) == 0,
          "setup owner B for context teardown");
    check(stats,
          xfer_buffer_borrow(&owner_a, 102u, BUFFER_BORROW_READ, &borrow_a) == 0,
          "setup borrow rooted in owner A");
    check(stats,
          xfer_buffer_borrow(&owner_b, 103u, BUFFER_BORROW_WRITE, &borrow_b) == 0,
          "setup borrow rooted in owner B");

    xfer_buffer_drop_context(100u);

    check(stats,
          !xfer_buffer_can_access(&owner_a.buffer, 102u, BUFFER_BORROW_READ),
          "context teardown revokes borrows rooted in torn-down owner");
    check(stats,
          xfer_buffer_can_access(&owner_b.buffer, 103u, BUFFER_BORROW_WRITE),
          "context teardown preserves unrelated borrows");
    check(stats,
          xfer_buffer_unborrow(&borrow_a) != 0,
          "revoked borrow handle cannot be unborrowed as active");
    check(stats,
          xfer_buffer_unborrow(&borrow_b) == 0,
          "unrelated borrow remains valid after foreign teardown");
    check(stats,
          xfer_buffer_release_owned(&owner_b) == 0,
          "unrelated owner can still release object after teardown");
}

static void test_negative_handle_and_zero_context_cases(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t other_owner = {0};
    xfer_buffer_owner_t forged_owner = {0};
    xfer_buffer_owner_t fetched = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t reborrow = {0};
    xfer_buffer_borrow_t forged_borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 110u, 256u, &owner) == 0,
          "setup primary owner for negative-handle cases");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 111u, 256u, &other_owner) == 0,
          "setup secondary owner for negative-handle cases");

    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 0u, &fetched) != 0,
          "get_owned rejects context_id == 0");
    check(stats,
          xfer_buffer_get_owned(&other_owner.buffer, 110u, &fetched) != 0,
          "get_owned rejects request for non-owned buffer");

    forged_owner.buffer = other_owner.buffer;
    forged_owner.owner_context_id = owner.owner_context_id;
    check(stats,
          xfer_buffer_release_owned(&forged_owner) != 0,
          "release_owned rejects non-owned buffer");

    check(stats,
          xfer_buffer_transfer_ownership(&owner, 0u) != 0,
          "transfer_ownership rejects new_context_id == 0");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 0u, BUFFER_BORROW_READ),
          "can_access rejects accessor_context_id == 0");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 110u, 0u),
          "can_access rejects zero requested flags");
    check(stats,
          !xfer_buffer_can_access(0, 110u, BUFFER_BORROW_READ),
          "can_access rejects null buffer");
    check(stats, !xfer_buffer_same_object(0, 110u, 110u), "same_object rejects null buffer");
    check(stats,
          !xfer_buffer_same_object(&owner.buffer, 110u, 0u),
          "same_object rejects owner_context_id == 0");

    check(stats,
          xfer_buffer_borrow(&owner, 112u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup borrow for negative unborrow cases");
    check(stats,
          xfer_buffer_reborrow(&borrow, 113u, BUFFER_BORROW_READ, &reborrow) == 0,
          "setup reborrow for negative unborrow cases");

    memset(&forged_borrow, 0, sizeof(forged_borrow));
    forged_borrow = borrow;
    forged_borrow.borrow_id = 0u;
    check(stats,
          xfer_buffer_unborrow(&forged_borrow) != 0,
          "unborrow rejects non-borrowed handle with zero borrow id");

    forged_borrow = borrow;
    forged_borrow.borrow_id = 0xFFFFFFFFu;
    check(stats,
          xfer_buffer_unborrow(&forged_borrow) != 0,
          "unborrow rejects non-borrowed handle with forged borrow id");

    check(stats,
          xfer_buffer_unborrow(&borrow) == 0,
          "original borrower unborrow cascades through downstream reborrow");
    check(stats,
          xfer_buffer_unborrow(&reborrow) != 0,
          "reborrower cannot unborrow already-cascade-revoked handle");
    check(stats,
          xfer_buffer_unborrow(&borrow) != 0,
          "original borrower cannot unborrow already-unborrowed handle");

    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "primary owner can release after negative-handle checks");
    check(stats,
          xfer_buffer_release_owned(&other_owner) == 0,
          "secondary owner can release after negative-handle checks");
}

static void test_stale_handle_and_identity_cases(test_stats_t* stats) {
    xfer_buffer_owner_t first_owner = {0};
    xfer_buffer_owner_t second_owner = {0};
    xfer_buffer_owner_t stale_owner = {0};
    xfer_buffer_owner_t current_owner = {0};
    xfer_buffer_borrow_t stale_borrow = {0};
    xfer_buffer_borrow_t active_borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 120u, 64u, &first_owner) == 0,
          "setup first owned object for stale-handle cases");
    stale_owner = first_owner;
    check(stats,
          xfer_buffer_release_owned(&first_owner) == 0,
          "release first object for stale-handle cases");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 120u, 64u, &second_owner) == 0,
          "acquire second owned object after release");
    check(stats,
          second_owner.buffer.buffer_id != stale_owner.buffer.buffer_id,
          "released object id is not immediately reused");
    check(stats,
          xfer_buffer_get_owned(&stale_owner.buffer, 120u, &current_owner) != 0,
          "stale released descriptor no longer resolves");
    check(stats,
          xfer_buffer_release_owned(&stale_owner) != 0,
          "stale released owner binding cannot release again");
    check(stats,
          xfer_buffer_transfer_ownership(&second_owner, 121u) == 0,
          "transfer setup succeeds for stale old-owner checks");
    check(stats,
          xfer_buffer_borrow(&second_owner, 122u, BUFFER_BORROW_READ, &active_borrow) != 0,
          "stale old owner cannot borrow after ownership transfer");
    check(stats,
          xfer_buffer_get_owned(&second_owner.buffer, 121u, &current_owner) == 0,
          "current owner can retrieve binding after transfer");
    check(stats,
          xfer_buffer_borrow(&current_owner, 122u, BUFFER_BORROW_READ, &stale_borrow) == 0,
          "current owner can still borrow after transfer");
    check(stats,
          xfer_buffer_unborrow(&stale_borrow) == 0,
          "cleanup borrow after stale old-owner checks");
    check(stats,
          xfer_buffer_release_owned(&current_owner) == 0,
          "cleanup current owner after stale-handle checks");
}

static void test_acquire_variable_size(test_stats_t* stats) {
    /* TRANSFER buffers are right-sized to the requested minimum_size, rounded up
     * to a whole number of pages. Verify the rounding, that distinct requests
     * yield distinct sizes (not a fixed slab), and that a large request (e.g. a
     * 4 MiB compositor backbuffer, which a fixed 2 MiB cap would reject)
     * succeeds. */
    uint32_t requests[] = {
        1u,                 /* -> 1 page  */
        4096u,              /* -> 1 page  (exact) */
        4097u,              /* -> 2 pages */
        100u * 1024u,       /* -> 25 pages */
        4u * 1024u * 1024u, /* 4 MiB backbuffer: over any fixed 2 MiB cap */
    };
    uint32_t ctx = 300u;
    for (uint32_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        xfer_buffer_owner_t owner = {0};
        uint32_t expect_bytes = ((requests[i] + 4095u) / 4096u) * 4096u;
        int ok = xfer_buffer_acquire(BUFFER_KIND_TRANSFER, ctx + i, requests[i], &owner) == 0;
        check(stats, ok, "variable-size acquire succeeds");
        check(stats,
              ok && owner.buffer.size_bytes == expect_bytes,
              "transfer size is minimum_size rounded up to whole pages");
        check(
            stats, ok && (owner.buffer.size_bytes % 4096u) == 0u, "transfer size is page-aligned");
        if (ok) {
            check(stats, xfer_buffer_release_owned(&owner) == 0, "variable-size acquire cleanup");
        }
    }
}

extern uint64_t g_stub_zeroed_pages;

/* A TRANSFER acquire takes its backing zeroed, every page of the page-rounded
 * size, so a fresh buffer reads as zeros. A FRAMEBUFFER acquire points at the
 * firmware framebuffer, which it must never clear.
 * Regression: #174 */
static void test_acquire_zeroes_transfer_backing(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    uint64_t zeroed = g_stub_zeroed_pages;
    int ok = xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 350u, 4097u, &owner) == 0;
    check(stats, ok, "#174 transfer acquire succeeds");
    check(stats,
          g_stub_zeroed_pages - zeroed == 2u,
          "#174 transfer acquire zeroes both pages of its backing");
    if (ok) {
        check(stats, xfer_buffer_release_owned(&owner) == 0, "#174 transfer acquire cleanup");
    }

    zeroed = g_stub_zeroed_pages;
    ok = xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 351u, 4096u, &owner) == 0;
    check(stats, ok, "#174 framebuffer acquire succeeds");
    check(stats, g_stub_zeroed_pages == zeroed, "#174 framebuffer acquire clears nothing");
    if (ok) {
        check(stats, xfer_buffer_release_owned(&owner) == 0, "#174 framebuffer acquire cleanup");
    }
}

static void test_acquire_capacity_semantics(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t framebuffer_owner = {0};
    uint32_t transfer_size = xfer_buffer_size(BUFFER_KIND_TRANSFER);
    uint32_t framebuffer_size = xfer_buffer_size(BUFFER_KIND_FRAMEBUFFER);

    (void)transfer_size;
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 200u, 1u, &owner) == 0,
          "acquire accepts a tiny minimum size");
    check(stats,
          owner.buffer.size_bytes == 4096u,
          "tiny transfer request is right-sized to a single page");
    check(stats,
          xfer_buffer_acquire(
              BUFFER_KIND_FRAMEBUFFER, 201u, framebuffer_size, &framebuffer_owner) == 0,
          "framebuffer acquire accepts exact intrinsic capacity");
    check(stats,
          framebuffer_owner.buffer.size_bytes == framebuffer_size,
          "framebuffer exact-capacity acquire yields full intrinsic capacity");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "capacity-semantics cleanup releases transfer object");
    check(stats,
          xfer_buffer_release_owned(&framebuffer_owner) == 0,
          "capacity-semantics cleanup releases framebuffer object");
}

static void test_get_release_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t fetched_a = {0};
    xfer_buffer_owner_t fetched_b = {0};
    xfer_buffer_owner_t forged_kind = {0};
    xfer_buffer_t nonexistent = {0};
    xfer_buffer_borrow_t borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 330u, 128u, &owner) == 0,
          "setup owner for extended get/release cases");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 330u, &fetched_a) == 0 &&
              xfer_buffer_get_owned(&owner.buffer, 330u, &fetched_b) == 0,
          "get_owned is repeatable and non-mutating");
    check(stats,
          fetched_a.buffer.buffer_id == fetched_b.buffer.buffer_id,
          "repeated get_owned returns the same object identity");

    nonexistent = owner.buffer;
    nonexistent.buffer_id = owner.buffer.buffer_id + 4242u;
    check(stats,
          xfer_buffer_get_owned(&nonexistent, 330u, &fetched_a) != 0,
          "get_owned rejects a nonexistent buffer id");

    check(stats,
          xfer_buffer_borrow(&owner, 331u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup borrower for get_owned-by-borrower case");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 331u, &fetched_a) != 0,
          "get_owned rejects a borrower that is not the owner");
    check(stats,
          xfer_buffer_unborrow(&borrow) == 0,
          "extended get/release cleanup unborrows helper borrow");

    forged_kind = owner;
    forged_kind.buffer.kind = BUFFER_KIND_FRAMEBUFFER;
    check(stats,
          xfer_buffer_release_owned(&forged_kind) != 0,
          "release_owned rejects a kind-mismatched owner binding");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "extended get/release cleanup releases owner object");
}

static void test_borrow_rights_matrix(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t stale_owner = {0};
    xfer_buffer_borrow_t write_borrow = {0};
    xfer_buffer_borrow_t rw_borrow = {0};
    xfer_buffer_borrow_t borrow_a = {0};
    xfer_buffer_borrow_t borrow_b = {0};
    xfer_buffer_borrow_t second = {0};
    xfer_buffer_borrow_t reused = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 210u, 256u, &owner) == 0,
          "setup owner for borrow rights matrix");

    check(stats,
          xfer_buffer_borrow(&owner, 211u, BUFFER_BORROW_WRITE, &write_borrow) == 0,
          "write-only borrow succeeds");
    check(stats,
          write_borrow.lender_context_id == 210u && write_borrow.borrower_context_id == 211u &&
              write_borrow.flags == BUFFER_BORROW_WRITE && write_borrow.borrow_id != 0u,
          "borrow handle records lender, borrower, flags and nonzero id");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 211u, BUFFER_BORROW_WRITE),
          "write-only borrower gains write access");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 211u, BUFFER_BORROW_READ),
          "write-only borrower does not gain read access");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 210u, BUFFER_BORROW_READ) &&
              xfer_buffer_can_access(&owner.buffer, 210u, BUFFER_BORROW_WRITE),
          "owner keeps implicit read/write access while lent out");

    check(stats,
          xfer_buffer_borrow(&owner, 212u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &rw_borrow) ==
              0,
          "read-write borrow succeeds");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 212u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE),
          "read-write borrower gains combined access");

    check(stats,
          xfer_buffer_borrow(&owner, 210u, BUFFER_BORROW_READ, &second) != 0,
          "transfer owner cannot borrow its own object to itself");
    check(stats,
          xfer_buffer_borrow(&owner, 211u, BUFFER_BORROW_READ, &second) != 0,
          "second borrow by the same borrower context is rejected");
    check(stats,
          xfer_buffer_borrow(&owner, 213u, 0x8u, &second) != 0,
          "borrow rejects high invalid flag bit");
    check(stats,
          xfer_buffer_borrow(&owner, 213u, 0xFFFFFFFFu, &second) != 0,
          "borrow rejects all-bits flags");
    check(stats,
          xfer_buffer_borrow(
              &owner, 213u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE | 0x4u, &second) != 0,
          "borrow rejects valid flags mixed with an invalid bit");

    stale_owner = owner;
    stale_owner.buffer.buffer_id = owner.buffer.buffer_id + 9999u;
    check(stats,
          xfer_buffer_borrow(&stale_owner, 214u, BUFFER_BORROW_READ, &second) != 0,
          "borrow rejects an owner binding for a nonexistent object");

    check(stats,
          xfer_buffer_unborrow(&write_borrow) == 0,
          "borrow rights matrix cleanup unborrows write borrow");
    check(stats,
          xfer_buffer_unborrow(&rw_borrow) == 0,
          "borrow rights matrix cleanup unborrows read-write borrow");

    check(stats,
          xfer_buffer_borrow(&owner, 211u, BUFFER_BORROW_READ, &reused) == 0,
          "a borrower context can borrow again after releasing its prior borrow");
    check(stats,
          xfer_buffer_unborrow(&reused) == 0,
          "borrow rights matrix cleanup unborrows reused borrow");

    check(stats,
          xfer_buffer_borrow(&owner, 215u, BUFFER_BORROW_READ, &borrow_a) == 0,
          "owner fans out a first borrow to a distinct context");
    check(stats,
          xfer_buffer_borrow(&owner, 216u, BUFFER_BORROW_READ, &borrow_b) == 0,
          "owner fans out a second borrow to another distinct context");
    check(
        stats, borrow_a.borrow_id != borrow_b.borrow_id, "fan-out borrows get distinct borrow ids");
    check(stats,
          xfer_buffer_unborrow(&borrow_a) == 0,
          "one fan-out borrow can be released independently");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 216u, BUFFER_BORROW_READ),
          "the sibling fan-out borrow keeps access after the other is released");
    check(stats,
          xfer_buffer_unborrow(&borrow_b) == 0,
          "the remaining fan-out borrow can be released");

    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "borrow rights matrix cleanup releases owner object");
}

static void test_simultaneous_multi_handle_borrowing_core(test_stats_t* stats) {
    xfer_buffer_owner_t request_owner = {0};
    xfer_buffer_owner_t reply_owner = {0};
    xfer_buffer_owner_t third_owner = {0};
    xfer_buffer_borrow_t request_read = {0};
    xfer_buffer_borrow_t reply_write = {0};
    xfer_buffer_borrow_t third_read = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 500u, 256u, &request_owner) == 0,
          "setup request owner for simultaneous multi-handle borrowing");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 501u, 256u, &reply_owner) == 0,
          "setup reply owner for simultaneous multi-handle borrowing");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 502u, 256u, &third_owner) == 0,
          "setup third owner for simultaneous multi-handle borrowing");

    check(stats,
          xfer_buffer_borrow(&request_owner, 510u, BUFFER_BORROW_READ, &request_read) == 0,
          "borrower acquires first live read borrow from request owner");
    check(stats,
          xfer_buffer_borrow(&reply_owner, 510u, BUFFER_BORROW_WRITE, &reply_write) == 0,
          "same borrower can simultaneously acquire a write borrow from a second owner");
    check(stats,
          xfer_buffer_can_access(&request_owner.buffer, 510u, BUFFER_BORROW_READ),
          "borrower keeps read access to first borrowed object while second borrow is active");
    check(stats,
          !xfer_buffer_can_access(&request_owner.buffer, 510u, BUFFER_BORROW_WRITE),
          "first borrowed object does not gain write access from second borrow");
    check(stats,
          xfer_buffer_can_access(&reply_owner.buffer, 510u, BUFFER_BORROW_WRITE),
          "borrower gains write access to second borrowed object");
    check(stats,
          !xfer_buffer_can_access(&reply_owner.buffer, 510u, BUFFER_BORROW_READ),
          "second borrowed object does not gain read access when only write was granted");
    check(stats,
          xfer_buffer_same_object(&request_owner.buffer, 510u, 500u),
          "first simultaneous borrow preserves request object identity");
    check(stats,
          xfer_buffer_same_object(&reply_owner.buffer, 510u, 501u),
          "second simultaneous borrow preserves reply object identity");

    check(stats,
          xfer_buffer_borrow(&third_owner, 510u, BUFFER_BORROW_READ, &third_read) == 0,
          "same borrower can hold a third simultaneous borrow from another owner");
    check(stats,
          xfer_buffer_can_access(&third_owner.buffer, 510u, BUFFER_BORROW_READ),
          "third simultaneous borrow grants access to its own object");

    check(stats,
          xfer_buffer_unborrow(&request_read) == 0,
          "releasing one simultaneous borrow succeeds independently");
    check(stats,
          !xfer_buffer_can_access(&request_owner.buffer, 510u, BUFFER_BORROW_READ),
          "released first borrow loses access");
    check(stats,
          xfer_buffer_can_access(&reply_owner.buffer, 510u, BUFFER_BORROW_WRITE),
          "second simultaneous borrow stays active after releasing the first");
    check(stats,
          xfer_buffer_can_access(&third_owner.buffer, 510u, BUFFER_BORROW_READ),
          "third simultaneous borrow stays active after releasing the first");

    check(stats,
          xfer_buffer_unborrow(&reply_write) == 0,
          "releasing the second simultaneous borrow succeeds independently");
    check(stats,
          !xfer_buffer_can_access(&reply_owner.buffer, 510u, BUFFER_BORROW_WRITE),
          "released second borrow loses access");
    check(stats,
          xfer_buffer_can_access(&third_owner.buffer, 510u, BUFFER_BORROW_READ),
          "third simultaneous borrow stays active after releasing the second");

    check(stats,
          xfer_buffer_unborrow(&third_read) == 0,
          "releasing the last simultaneous borrow succeeds");
    check(stats,
          xfer_buffer_release_owned(&request_owner) == 0,
          "simultaneous multi-handle cleanup releases request owner object");
    check(stats,
          xfer_buffer_release_owned(&reply_owner) == 0,
          "simultaneous multi-handle cleanup releases reply owner object");
    check(stats,
          xfer_buffer_release_owned(&third_owner) == 0,
          "simultaneous multi-handle cleanup releases third owner object");
}

static void test_simultaneous_multi_handle_borrowing_broker_pattern(test_stats_t* stats) {
    xfer_buffer_owner_t caller_payload = {0};
    xfer_buffer_owner_t broker_plan = {0};
    xfer_buffer_owner_t aux_payload = {0};
    xfer_buffer_borrow_t caller_read = {0};
    xfer_buffer_borrow_t plan_write = {0};
    xfer_buffer_borrow_t aux_read = {0};
    xfer_buffer_borrow_t downstream = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 520u, 512u, &caller_payload) == 0,
          "setup caller payload object for broker pattern");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 521u, 512u, &broker_plan) == 0,
          "setup broker plan object for broker pattern");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 522u, 512u, &aux_payload) == 0,
          "setup auxiliary payload object for broker pattern");

    check(stats,
          xfer_buffer_borrow(&caller_payload, 530u, BUFFER_BORROW_READ, &caller_read) == 0,
          "broker receives a read borrow for the caller payload");
    check(stats,
          xfer_buffer_borrow(&broker_plan, 530u, BUFFER_BORROW_WRITE, &plan_write) == 0,
          "broker simultaneously receives a write borrow for the plan buffer");
    check(stats,
          xfer_buffer_can_access(&caller_payload.buffer, 530u, BUFFER_BORROW_READ),
          "broker can read the caller payload while holding the plan write borrow");
    check(stats,
          xfer_buffer_can_access(&broker_plan.buffer, 530u, BUFFER_BORROW_WRITE),
          "broker can write the plan buffer while holding the caller read borrow");

    check(stats,
          xfer_buffer_borrow(&aux_payload, 530u, BUFFER_BORROW_READ, &aux_read) == 0,
          "broker can hold an additional simultaneous payload borrow");
    check(stats,
          xfer_buffer_can_access(&aux_payload.buffer, 530u, BUFFER_BORROW_READ),
          "broker gains access to the additional simultaneous payload borrow");

    check(stats,
          xfer_buffer_reborrow(&caller_read, 531u, BUFFER_BORROW_READ, &downstream) == 0,
          "broker can reborrow the caller payload downstream while still holding other borrows");
    check(stats,
          xfer_buffer_can_access(&caller_payload.buffer, 531u, BUFFER_BORROW_READ),
          "downstream component gains access to the reborrowed caller payload");
    check(stats,
          xfer_buffer_can_access(&broker_plan.buffer, 530u, BUFFER_BORROW_WRITE),
          "broker retains simultaneous write access to the plan buffer after reborrowing caller "
          "payload");
    check(stats,
          xfer_buffer_can_access(&aux_payload.buffer, 530u, BUFFER_BORROW_READ),
          "broker retains the auxiliary simultaneous borrow after reborrowing caller payload");

    check(stats,
          xfer_buffer_unborrow(&plan_write) == 0,
          "broker can release the plan write borrow independently");
    check(stats,
          !xfer_buffer_can_access(&broker_plan.buffer, 530u, BUFFER_BORROW_WRITE),
          "broker loses plan-buffer access after releasing the plan write borrow");
    check(stats,
          xfer_buffer_can_access(&caller_payload.buffer, 530u, BUFFER_BORROW_READ),
          "caller payload borrow remains live after releasing the plan write borrow");
    check(stats,
          xfer_buffer_can_access(&aux_payload.buffer, 530u, BUFFER_BORROW_READ),
          "auxiliary borrow remains live after releasing the plan write borrow");
    check(stats,
          xfer_buffer_can_access(&caller_payload.buffer, 531u, BUFFER_BORROW_READ),
          "downstream reborrow remains live after releasing the unrelated plan write borrow");

    check(stats,
          xfer_buffer_unborrow(&caller_read) == 0,
          "releasing the broker's caller-payload borrow cascades only along that borrow tree");
    check(stats,
          !xfer_buffer_can_access(&caller_payload.buffer, 530u, BUFFER_BORROW_READ),
          "broker loses caller-payload access after releasing that borrow");
    check(stats,
          !xfer_buffer_can_access(&caller_payload.buffer, 531u, BUFFER_BORROW_READ),
          "downstream reborrow is revoked when the broker releases the caller-payload borrow");
    check(stats,
          xfer_buffer_can_access(&aux_payload.buffer, 530u, BUFFER_BORROW_READ),
          "unrelated auxiliary borrow remains live after caller-payload cascade");

    check(stats,
          xfer_buffer_unborrow(&aux_read) == 0,
          "broker can release the remaining simultaneous auxiliary borrow");
    check(stats,
          xfer_buffer_release_owned(&caller_payload) == 0,
          "broker-pattern cleanup releases caller payload object");
    check(stats,
          xfer_buffer_release_owned(&broker_plan) == 0,
          "broker-pattern cleanup releases plan object");
    check(stats,
          xfer_buffer_release_owned(&aux_payload) == 0,
          "broker-pattern cleanup releases auxiliary object");
}

static void test_borrow_rejects_released_object(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t stale = {0};
    xfer_buffer_borrow_t borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 217u, 128u, &owner) == 0,
          "setup owner for released-object borrow rejection");
    stale = owner;
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "release object before borrowing from a stale binding");
    check(stats,
          xfer_buffer_borrow(&stale, 218u, BUFFER_BORROW_READ, &borrow) != 0,
          "borrow rejects a released (destroyed) object");
    check(stats,
          xfer_buffer_transfer_ownership(&stale, 219u) != 0,
          "transfer rejects a released (destroyed) object");
}

static void test_can_access_matrix(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t stale = {0};
    xfer_buffer_borrow_t read_borrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 220u, 256u, &owner) == 0,
          "setup owner for can_access matrix");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 220u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE),
          "owner satisfies a combined read/write access check");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 220u, 0x4u),
          "can_access rejects an invalid requested flag bit");

    check(stats,
          xfer_buffer_borrow(&owner, 221u, BUFFER_BORROW_READ, &read_borrow) == 0,
          "setup read-only borrow for can_access matrix");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 221u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE),
          "read-only borrower fails a combined read/write access check");
    check(stats,
          xfer_buffer_unborrow(&read_borrow) == 0,
          "can_access matrix cleanup unborrows read borrow");

    stale = owner;
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "release object for released-buffer can_access check");
    check(stats,
          !xfer_buffer_can_access(&stale.buffer, 220u, BUFFER_BORROW_READ),
          "can_access denies access on a released object");
}

static void test_same_object_matrix(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 240u, 256u, &owner) == 0,
          "setup owner for same_object matrix");
    check(stats,
          xfer_buffer_same_object(&owner.buffer, 240u, 240u),
          "same_object holds for the owner against itself");
    check(stats,
          !xfer_buffer_same_object(&owner.buffer, 240u, 241u),
          "same_object rejects a wrong owner context id");
    check(stats,
          !xfer_buffer_same_object(&owner.buffer, 242u, 240u),
          "same_object rejects an unrelated accessor");
    check(stats,
          !xfer_buffer_same_object(&owner.buffer, 0u, 240u),
          "same_object rejects accessor_context_id == 0");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "same_object matrix cleanup releases owner object");
}

static void test_framebuffer_borrow_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t second = {0};
    xfer_buffer_borrow_t reborrow = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 260u, 128u, &owner) == 0,
          "setup framebuffer owner for extended policy");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 260u, BUFFER_BORROW_WRITE),
          "framebuffer owner has implicit access");
    check(stats,
          xfer_buffer_borrow(&owner, 260u, 0u, &borrow) != 0,
          "framebuffer local borrow rejects zero flags");
    check(stats,
          xfer_buffer_borrow(&owner, 260u, 0x4u, &borrow) != 0,
          "framebuffer local borrow rejects invalid flags");
    check(stats,
          xfer_buffer_borrow(&owner, 260u, BUFFER_BORROW_READ, &borrow) == 0,
          "framebuffer local borrow allows read flags");
    check(stats,
          xfer_buffer_borrow(&owner, 260u, BUFFER_BORROW_WRITE, &second) != 0,
          "framebuffer rejects a second concurrent local borrow");
    check(stats,
          xfer_buffer_reborrow(&borrow, 261u, BUFFER_BORROW_READ, &reborrow) != 0,
          "framebuffer borrow cannot be reborrowed");
    check(stats,
          xfer_buffer_unborrow(&borrow) == 0,
          "framebuffer extended cleanup unborrows local borrow");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "framebuffer extended cleanup releases owner object");
}

static void test_reborrow_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t rw_upstream = {0};
    xfer_buffer_borrow_t narrowed = {0};
    xfer_buffer_borrow_t level_a = {0};
    xfer_buffer_borrow_t level_b = {0};
    xfer_buffer_borrow_t level_c = {0};
    xfer_buffer_borrow_t fanout = {0};
    xfer_buffer_borrow_t bad = {0};
    xfer_buffer_borrow_t inactive_src = {0};
    xfer_buffer_borrow_t inactive_child = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 280u, 512u, &owner) == 0,
          "setup owner for extended reborrow cases");
    check(stats,
          xfer_buffer_borrow(
              &owner, 281u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &rw_upstream) == 0,
          "setup read-write upstream borrow for narrowing");
    check(stats,
          xfer_buffer_reborrow(&rw_upstream, 282u, 0x4u, &bad) != 0,
          "reborrow rejects invalid flag bits");
    check(stats,
          xfer_buffer_reborrow(&rw_upstream, 0u, BUFFER_BORROW_READ, &bad) != 0,
          "reborrow rejects zero borrower context");
    check(stats,
          xfer_buffer_reborrow(&rw_upstream, 282u, BUFFER_BORROW_READ, 0) != 0,
          "reborrow rejects null out_borrow");
    check(stats,
          xfer_buffer_reborrow(&rw_upstream, 282u, BUFFER_BORROW_READ, &narrowed) == 0,
          "reborrow narrows read-write upstream to read-only downstream");
    check(stats,
          narrowed.lender_context_id == 281u,
          "reborrow records the upstream borrower as the downstream lender");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 282u, BUFFER_BORROW_READ) &&
              !xfer_buffer_can_access(&owner.buffer, 282u, BUFFER_BORROW_WRITE),
          "narrowed downstream borrower holds only the narrowed right");
    check(stats,
          xfer_buffer_reborrow(&narrowed, 283u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &bad) !=
              0,
          "reborrow cannot amplify beyond a narrowed upstream borrow");
    check(stats,
          xfer_buffer_reborrow(&rw_upstream, 281u, BUFFER_BORROW_READ, &bad) != 0,
          "reborrow rejects a downstream context that already holds a borrow");

    check(stats,
          xfer_buffer_reborrow(&narrowed, 284u, BUFFER_BORROW_READ, &fanout) == 0,
          "one upstream reborrow can fan out to multiple downstream borrowers");
    check(stats,
          fanout.borrow_id != narrowed.borrow_id,
          "fan-out reborrow gets a distinct borrow id");

    check(stats,
          xfer_buffer_unborrow(&fanout) == 0,
          "reborrow extended cleanup unborrows fan-out downstream");
    check(stats,
          xfer_buffer_unborrow(&narrowed) == 0,
          "reborrow extended cleanup unborrows narrowed downstream");
    check(stats,
          xfer_buffer_unborrow(&rw_upstream) == 0,
          "reborrow extended cleanup unborrows upstream borrow");

    check(stats,
          xfer_buffer_borrow(&owner, 285u, BUFFER_BORROW_READ, &level_a) == 0,
          "setup multi-level chain level A");
    check(stats,
          xfer_buffer_reborrow(&level_a, 286u, BUFFER_BORROW_READ, &level_b) == 0,
          "setup multi-level chain level B");
    check(stats,
          xfer_buffer_reborrow(&level_b, 287u, BUFFER_BORROW_READ, &level_c) == 0,
          "setup multi-level chain level C (three levels deep)");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 287u, BUFFER_BORROW_READ),
          "deepest chain borrower gains reborrowed access");
    check(stats,
          xfer_buffer_same_object(&owner.buffer, 287u, 280u),
          "deep reborrow preserves original object identity");
    check(stats,
          xfer_buffer_unborrow(&level_a) == 0,
          "unborrowing the chain root cascades through all downstream levels");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 287u, BUFFER_BORROW_READ),
          "deepest chain borrower loses access after root cascade");

    check(stats,
          xfer_buffer_borrow(&owner, 288u, BUFFER_BORROW_READ, &inactive_src) == 0,
          "setup upstream for inactive/forged reborrow checks");
    inactive_child = inactive_src;
    inactive_child.borrow_id = inactive_src.borrow_id + 7777u;
    check(stats,
          xfer_buffer_reborrow(&inactive_child, 289u, BUFFER_BORROW_READ, &bad) != 0,
          "reborrow rejects a forged upstream borrow id");
    check(stats, xfer_buffer_unborrow(&inactive_src) == 0, "release upstream to make it inactive");
    check(stats,
          xfer_buffer_reborrow(&inactive_src, 289u, BUFFER_BORROW_READ, &bad) != 0,
          "reborrow rejects an inactive (already unborrowed) upstream");

    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "reborrow extended cleanup releases owner object");
}

static void test_owner_dma_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t stale = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    xfer_buffer_dma_mapping_t second = {0};
    uint32_t size = 0;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 350u, 4096u, &owner) == 0,
          "setup owner for extended owner-side DMA");
    size = owner.buffer.size_bytes;

    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, 0) != 0,
          "dma_map_owned rejects null out_mapping");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 64u, 0u, &mapping) != 0,
          "dma_map_owned rejects zero direction flags");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, size + 1u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_owned rejects length larger than the object");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, size - 64u, 128u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) !=
              0,
          "dma_map_owned rejects a range that overruns the object end");

    stale = owner;
    stale.buffer.buffer_id = owner.buffer.buffer_id + 5150u;
    check(stats,
          xfer_buffer_dma_map_owned(&stale, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_owned rejects a nonexistent owner binding");

    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, size, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
          "owner-side DMA maps the full object range FROM_DEVICE");
    check(stats,
          mapping.offset == 0u && mapping.length == size &&
              mapping.direction_flags == WASMOS_DMA_DIR_FROM_DEVICE &&
              mapping.attached_via_borrow == 0u && mapping.device_addr != 0u,
          "owner-side full-range mapping records offset, length, direction and address");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &second) != 0,
          "owner-side DMA rejects a second concurrent mapping");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "owner-side full-range DMA unmap succeeds");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, size - 64u, 64u, WASMOS_DMA_DIR_BIDIR, &mapping) == 0,
          "owner-side DMA remaps a boundary range bidirectionally after unmap");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "owner-side boundary DMA unmap succeeds");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "extended owner DMA cleanup releases owner object");
}

static void test_borrow_dma_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t read_borrow = {0};
    xfer_buffer_borrow_t write_borrow = {0};
    xfer_buffer_borrow_t rw_borrow = {0};
    xfer_buffer_borrow_t forged = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    xfer_buffer_dma_mapping_t second = {0};
    uint32_t size = 0;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 370u, 4096u, &owner) == 0,
          "setup owner for extended borrow-side DMA");
    size = owner.buffer.size_bytes;

    check(stats,
          xfer_buffer_borrow(&owner, 371u, BUFFER_BORROW_READ, &read_borrow) == 0,
          "setup read-only borrow for extended DMA checks");
    check(stats,
          xfer_buffer_dma_map_borrow(0, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_borrow rejects null borrow handle");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, 0) != 0,
          "dma_map_borrow rejects null out_mapping");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, 0u, &mapping) != 0,
          "dma_map_borrow rejects zero direction flags");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 0u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_borrow rejects zero length");
    check(stats,
          xfer_buffer_dma_map_borrow(
              &read_borrow, 0u, size + 1u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_borrow rejects length larger than the object");
    check(stats,
          xfer_buffer_dma_map_borrow(
              &read_borrow, size - 64u, 128u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_borrow rejects a range that overruns the object end");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, WASMOS_DMA_DIR_BIDIR, &mapping) != 0,
          "borrow DMA rejects bidirectional mapping on read-only access");

    forged = read_borrow;
    forged.borrow_id = read_borrow.borrow_id + 6161u;
    check(stats,
          xfer_buffer_dma_map_borrow(&forged, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) != 0,
          "dma_map_borrow rejects a forged borrow id");

    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, size, WASMOS_DMA_DIR_TO_DEVICE, &mapping) ==
              0,
          "borrow DMA maps the full object range on read access");
    check(stats,
          mapping.attached_via_borrow == 1u && mapping.borrow_id == read_borrow.borrow_id &&
              mapping.length == size && mapping.device_addr != 0u,
          "borrow-side mapping records borrow attachment, id, length and address");
    check(stats,
          xfer_buffer_dma_map_borrow(&read_borrow, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &second) != 0,
          "borrow DMA rejects a second concurrent mapping on the same borrow");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "borrow DMA full-range unmap succeeds");
    check(stats,
          xfer_buffer_unborrow(&read_borrow) == 0,
          "extended borrow DMA cleanup unborrows read borrow");

    check(stats,
          xfer_buffer_borrow(&owner, 372u, BUFFER_BORROW_WRITE, &write_borrow) == 0,
          "setup write-only borrow for bidirectional rejection");
    check(stats,
          xfer_buffer_dma_map_borrow(&write_borrow, 0u, 64u, WASMOS_DMA_DIR_BIDIR, &mapping) != 0,
          "borrow DMA rejects bidirectional mapping on write-only access");
    check(stats,
          xfer_buffer_unborrow(&write_borrow) == 0,
          "extended borrow DMA cleanup unborrows write borrow");

    check(stats,
          xfer_buffer_borrow(&owner, 373u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &rw_borrow) ==
              0,
          "setup read-write borrow for boundary DMA");
    check(stats,
          xfer_buffer_dma_map_borrow(&rw_borrow, size - 64u, 64u, WASMOS_DMA_DIR_BIDIR, &mapping) ==
              0,
          "borrow DMA maps a boundary range on read-write access");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "borrow DMA boundary unmap succeeds");
    check(stats,
          xfer_buffer_unborrow(&rw_borrow) == 0,
          "extended borrow DMA cleanup unborrows read-write borrow");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "extended borrow DMA cleanup releases owner object");
}

static void test_dma_sync_unmap_negatives(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    xfer_buffer_dma_mapping_t empty = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 400u, 4096u, &owner) == 0,
          "setup owner for DMA sync/unmap negatives");
    check(stats, xfer_buffer_dma_sync(0, 0u, 16u) != 0, "dma_sync rejects a null mapping");
    check(stats, xfer_buffer_dma_unmap(0) != 0, "dma_unmap rejects a null mapping");
    check(
        stats, xfer_buffer_dma_sync(&empty, 0u, 16u) != 0, "dma_sync rejects an inactive mapping");
    check(stats, xfer_buffer_dma_unmap(&empty) != 0, "dma_unmap rejects an inactive mapping");

    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 128u, WASMOS_DMA_DIR_BIDIR, &mapping) == 0,
          "setup owner DMA mapping for sync range checks");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 32u, 32u) == 0,
          "dma_sync accepts an interior sub-window of the mapped range");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 0u, 0u) != 0,
          "dma_sync rejects a zero-length sub-window");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 129u, 1u) != 0,
          "dma_sync rejects an offset past the mapped range");
    check(stats,
          xfer_buffer_dma_sync(&mapping, 64u, 128u) != 0,
          "dma_sync rejects a sub-window that overruns the mapped range");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0,
          "DMA sync/unmap negatives cleanup unmaps owner mapping");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) != 0,
          "dma_unmap rejects a double unmap of the same mapping");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "DMA sync/unmap negatives cleanup releases owner object");
}

static void test_transfer_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t new_owner = {0};
    xfer_buffer_owner_t forged_kind = {0};
    xfer_buffer_owner_t nonexistent = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 310u, 128u, &owner) == 0,
          "setup owner for extended transfer cases");

    nonexistent = owner;
    nonexistent.buffer.buffer_id = owner.buffer.buffer_id + 3131u;
    check(stats,
          xfer_buffer_transfer_ownership(&nonexistent, 311u) != 0,
          "transfer rejects a nonexistent object binding");
    forged_kind = owner;
    forged_kind.buffer.kind = BUFFER_KIND_FRAMEBUFFER;
    check(stats,
          xfer_buffer_transfer_ownership(&forged_kind, 311u) != 0,
          "transfer rejects a kind-mismatched owner binding");

    check(stats,
          xfer_buffer_transfer_ownership(&owner, 311u) == 0,
          "transfer ownership to a new context succeeds");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 311u, BUFFER_BORROW_READ) &&
              xfer_buffer_can_access(&owner.buffer, 311u, BUFFER_BORROW_WRITE),
          "the new owner has implicit read/write access after transfer");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 310u, BUFFER_BORROW_READ),
          "the previous owner loses access after transfer");
    check(stats,
          xfer_buffer_transfer_ownership(&owner, 312u) != 0,
          "the stale previous-owner binding cannot transfer the object again");

    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 311u, &new_owner) == 0,
          "extended transfer fetches the current owner for cleanup");
    check(stats,
          xfer_buffer_release_owned(&new_owner) == 0,
          "extended transfer cleanup releases the transferred object");
}

static void test_context_teardown_extended(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t reacquired = {0};
    xfer_buffer_owner_t fetched = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_dma_mapping_t mapping = {0};

    xfer_buffer_drop_context(0u);
    check(stats, 1, "drop_context(0) is a safe no-op");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 420u, 256u, &owner) == 0,
          "setup owner for teardown-of-borrower case");
    check(stats,
          xfer_buffer_borrow(&owner, 421u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup borrow held by the context to be torn down");
    xfer_buffer_drop_context(421u);
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 421u, BUFFER_BORROW_READ),
          "tearing down a borrower revokes the borrow it held");
    check(stats,
          xfer_buffer_unborrow(&borrow) != 0,
          "the torn-down borrower's handle is no longer active");
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 420u, &fetched) == 0,
          "the owner still owns its object after a borrower teardown");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "owner releases object after borrower teardown");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 422u, 256u, &owner) == 0,
          "setup owner for teardown-clears-DMA case");
    check(stats,
          xfer_buffer_borrow(&owner, 423u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup borrow for teardown-clears-DMA case");
    check(stats,
          xfer_buffer_dma_map_borrow(&borrow, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) == 0,
          "setup active borrow-side DMA before teardown");
    xfer_buffer_drop_context(423u);
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 423u, BUFFER_BORROW_READ),
          "teardown revokes the borrow whose DMA was active");
    check(stats,
          xfer_buffer_borrow(&owner, 423u, BUFFER_BORROW_READ, &borrow) == 0,
          "the buffer is reusable by a fresh borrow after DMA-holding teardown");
    check(stats,
          xfer_buffer_unborrow(&borrow) == 0,
          "teardown-clears-DMA cleanup unborrows the fresh borrow");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "teardown-clears-DMA cleanup releases owner object");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 424u, 256u, &owner) == 0,
          "setup owner for teardown-of-owner case");
    xfer_buffer_drop_context(424u);
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 424u, &fetched) != 0,
          "get_owned fails for an owner whose context was torn down");
    check(stats,
          xfer_buffer_release_owned(&owner) != 0,
          "release_owned fails for an owner whose context was torn down");
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 424u, 256u, &reacquired) == 0,
          "a torn-down owner context can acquire a fresh object");
    check(stats,
          xfer_buffer_release_owned(&reacquired) == 0,
          "teardown-of-owner cleanup releases the re-acquired object");
}

static void test_object_phys(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_owner_t other = {0};
    xfer_buffer_owner_t framebuffer = {0};
    xfer_buffer_owner_t current = {0};
    xfer_buffer_t stale = {0};
    xfer_buffer_t nul = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    uint64_t phys = 0;

    check(stats, xfer_buffer_object_phys(0) == 0u, "object_phys rejects a null buffer");
    check(
        stats, xfer_buffer_object_phys(&nul) == 0u, "object_phys returns 0 for a zero descriptor");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 600u, 4096u, &owner) == 0,
          "setup owned transfer object for object_phys");
    phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats, phys != 0u, "object_phys returns nonzero backing for a live object");
    check(stats, (phys & 0xFFFu) == 0u, "transfer object phys base is page-aligned");

    stale = owner.buffer;
    stale.buffer_id = owner.buffer.buffer_id + 7000u;
    check(stats,
          xfer_buffer_object_phys(&stale) == 0u,
          "object_phys returns 0 for a nonexistent buffer id");
    stale = owner.buffer;
    stale.kind = BUFFER_KIND_FRAMEBUFFER;
    check(stats,
          xfer_buffer_object_phys(&stale) == 0u,
          "object_phys returns 0 for a kind-mismatched descriptor");

    check(stats,
          xfer_buffer_dma_map_owned(&owner, 0u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) == 0,
          "map owner DMA at offset 0 to cross-check object_phys");
    check(stats,
          mapping.device_addr == phys,
          "DMA device_addr at offset 0 equals the object phys base");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "unmap offset-0 DMA cross-check");
    check(stats,
          xfer_buffer_dma_map_owned(&owner, 128u, 64u, WASMOS_DMA_DIR_TO_DEVICE, &mapping) == 0,
          "map owner DMA at a nonzero offset to cross-check object_phys");
    check(stats,
          mapping.device_addr == phys + 128u,
          "DMA device_addr equals the object phys base plus the offset");
    check(stats,
          (mapping.device_addr & 0xFFFu) != 0u,
          "DMA device_addr with a sub-page offset is intentionally not page-aligned");
    check(stats, xfer_buffer_dma_unmap(&mapping) == 0, "unmap offset DMA cross-check");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 601u, 4096u, &other) == 0,
          "setup a second transfer object for object_phys");
    check(stats,
          xfer_buffer_object_phys(&other.buffer) != 0u,
          "second transfer object has nonzero backing");
    check(stats,
          xfer_buffer_object_phys(&other.buffer) != phys,
          "distinct transfer objects have distinct backing");

    check(stats,
          xfer_buffer_transfer_ownership(&owner, 602u) == 0,
          "transfer ownership to check phys stability");
    check(stats,
          xfer_buffer_object_phys(&owner.buffer) == phys,
          "object phys is unchanged by ownership transfer");

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 603u, 64u, &framebuffer) == 0,
          "setup framebuffer object for object_phys");
    check(stats,
          xfer_buffer_object_phys(&framebuffer.buffer) != 0u,
          "framebuffer object has nonzero backing");
    check(stats,
          (xfer_buffer_object_phys(&framebuffer.buffer) & 0xFFFu) == 0u,
          "framebuffer object phys base is page-aligned");

    stale = owner.buffer;
    check(stats,
          xfer_buffer_get_owned(&owner.buffer, 602u, &current) == 0,
          "fetch current owner before releasing for object_phys stale check");
    check(stats,
          xfer_buffer_release_owned(&current) == 0,
          "release transfer object for object_phys stale check");
    check(stats,
          xfer_buffer_object_phys(&stale) == 0u,
          "object_phys returns 0 for a released object");

    check(stats,
          xfer_buffer_release_owned(&other) == 0,
          "object_phys cleanup releases the second transfer object");
    check(stats,
          xfer_buffer_release_owned(&framebuffer) == 0,
          "object_phys cleanup releases the framebuffer object");
}

static void test_describe(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_t desc = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 700u, 256u, &owner) == 0,
          "setup owned object for describe");

    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 700u, 0) != 0,
          "describe rejects null out");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 0u, &desc) != 0,
          "describe rejects zero context");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id + 8000u, BUFFER_KIND_TRANSFER, 700u, &desc) !=
              0,
          "describe rejects a nonexistent buffer id");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_FRAMEBUFFER, 700u, &desc) != 0,
          "describe rejects a kind mismatch");

    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 700u, &desc) == 0,
          "owner can describe its own object");
    check(stats,
          desc.buffer_id == owner.buffer.buffer_id && desc.kind == owner.buffer.kind &&
              desc.size_bytes == owner.buffer.size_bytes,
          "describe returns the full descriptor for the owner");

    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 701u, &desc) != 0,
          "describe denies a context with no relationship to the object");

    check(stats,
          xfer_buffer_borrow(&owner, 701u, BUFFER_BORROW_READ, &borrow) == 0,
          "setup borrow for describe access check");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 701u, &desc) == 0,
          "an active borrower can describe the borrowed object");
    check(stats,
          desc.size_bytes == owner.buffer.size_bytes,
          "describe returns the full descriptor for a borrower");
    check(stats, xfer_buffer_unborrow(&borrow) == 0, "release borrow for describe access check");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 701u, &desc) != 0,
          "describe denies a former borrower after unborrow");

    check(stats, xfer_buffer_release_owned(&owner) == 0, "describe cleanup releases the object");
    check(stats,
          xfer_buffer_describe(owner.buffer.buffer_id, BUFFER_KIND_TRANSFER, 700u, &desc) != 0,
          "describe rejects a released object");
}

static void test_get_borrowed(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t fetched = {0};
    xfer_buffer_dma_mapping_t map_from_map = {0};
    xfer_buffer_dma_mapping_t map_from_get = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 800u, 4096u, &owner) == 0,
          "setup owner for get_borrowed");
    check(stats,
          xfer_buffer_borrow(&owner, 801u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &borrow) == 0,
          "setup borrow for get_borrowed");

    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 801u, 0, 0) != 0,
          "get_borrowed rejects null out_borrow");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 0u, &fetched, 0) != 0,
          "get_borrowed rejects zero context");
    check(stats,
          xfer_buffer_get_borrowed(0u, 801u, &fetched, 0) != 0,
          "get_borrowed rejects zero borrow id");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id + 9000u, 801u, &fetched, 0) != 0,
          "get_borrowed rejects a forged borrow id");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 802u, &fetched, 0) != 0,
          "get_borrowed denies a context that is not the borrower");

    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 801u, &fetched, &map_from_get) == 0,
          "borrower can get its borrow binding by id");
    check(stats,
          fetched.borrow_id == borrow.borrow_id &&
              fetched.buffer.buffer_id == owner.buffer.buffer_id &&
              fetched.borrower_context_id == 801u && fetched.lender_context_id == 800u &&
              fetched.flags == (BUFFER_BORROW_READ | BUFFER_BORROW_WRITE) &&
              fetched.buffer.size_bytes == owner.buffer.size_bytes,
          "get_borrowed reconstructs the full borrow binding");
    check(stats, map_from_get.active == 0u, "get_borrowed reports no active mapping before DMA");

    check(stats,
          xfer_buffer_dma_map_borrow(&borrow, 128u, 256u, WASMOS_DMA_DIR_BIDIR, &map_from_map) == 0,
          "map DMA on the borrow for get_borrowed round-trip");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 801u, &fetched, &map_from_get) == 0,
          "get_borrowed after DMA map succeeds");
    check(stats,
          map_from_get.active == 1u && map_from_get.attached_via_borrow == 1u &&
              map_from_get.borrow_id == borrow.borrow_id && map_from_get.offset == 128u &&
              map_from_get.length == 256u && map_from_get.direction_flags == WASMOS_DMA_DIR_BIDIR &&
              map_from_get.device_addr == map_from_map.device_addr,
          "get_borrowed reconstructs the active mapping matching dma_map_borrow");

    /* The reconstructed mapping drives the existing sync/unmap ops. */
    check(stats,
          xfer_buffer_dma_sync(&map_from_get, 0u, 256u) == 0,
          "reconstructed mapping syncs a valid subrange");
    check(stats,
          xfer_buffer_dma_sync(&map_from_get, 0u, 257u) != 0,
          "reconstructed mapping rejects an out-of-range sync");
    check(stats,
          xfer_buffer_dma_unmap(&map_from_get) == 0,
          "reconstructed mapping unmaps the borrow DMA");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 801u, &fetched, &map_from_get) == 0 &&
              map_from_get.active == 0u,
          "get_borrowed reports no active mapping after unmap");

    check(stats, xfer_buffer_unborrow(&borrow) == 0, "unborrow the get_borrowed test borrow");
    check(stats,
          xfer_buffer_get_borrowed(borrow.borrow_id, 801u, &fetched, 0) != 0,
          "get_borrowed rejects a released borrow id");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "get_borrowed cleanup releases the owner object");
}

/* Runs every case in a fixed order — the registry is a process-wide singleton
 * and the cases clean up after themselves rather than resetting it, so the
 * order is part of the fixture. Exits 1 when any check failed, 0 otherwise. */
/* xfer_buffer_check_lent answers a server that is a grantee of many clients'
 * buffers: does the client naming this buffer hold the grant that reached me,
 * with the rights I am about to use? Only the exact (borrower, lender) edge
 * counts -- not another lender's grant, not an upstream owner of a reborrow,
 * not owning the object -- and only while it is live. */
static void test_check_lent(test_stats_t* stats) {
    xfer_buffer_owner_t a = {0};
    xfer_buffer_owner_t b = {0};
    xfer_buffer_borrow_t a_to_server = {0};
    xfer_buffer_borrow_t b_to_server = {0};
    xfer_buffer_borrow_t a_to_relay = {0};
    xfer_buffer_borrow_t relay_to_other = {0};
    const uint32_t server = 91u;
    const uint32_t relay = 92u;
    const uint32_t other = 93u;
    const uint32_t rw = BUFFER_BORROW_READ | BUFFER_BORROW_WRITE;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 90u, 128u, &a) == 0 &&
              xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 94u, 128u, &b) == 0,
          "check_lent: two clients own a buffer each");
    check(stats,
          xfer_buffer_borrow(&a, server, rw, &a_to_server) == 0 &&
              xfer_buffer_borrow(&b, server, BUFFER_BORROW_READ, &b_to_server) == 0,
          "check_lent: both lend theirs to the server, b READ only");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, server, 90u, rw, NULL) == WASMOS_ERR_NONE,
          "check_lent: a's buffer, named by a, with the rights a lent");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, server, 94u, BUFFER_BORROW_READ, NULL) ==
              WASMOS_ERR_XFER_BUFFER_NOT_LENDER,
          "check_lent: a's buffer named by b");
    uint32_t found = 0;
    check(stats,
          xfer_buffer_check_lent(b.buffer.buffer_id, server, 94u, BUFFER_BORROW_READ, &found) ==
                  WASMOS_ERR_NONE &&
              found == b_to_server.borrow_id,
          "check_lent: b's buffer for reading, naming the borrow it checked");
    check(stats,
          xfer_buffer_check_lent(b.buffer.buffer_id, server, 94u, rw, NULL) ==
              WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS,
          "check_lent: b's buffer for writing, which b did not lend");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, 90u, 90u, BUFFER_BORROW_READ, NULL) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "check_lent: owning the object is not holding a borrow on it");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, other, 90u, BUFFER_BORROW_READ, NULL) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "check_lent: a context holding no borrow");
    /* A relay's reborrow is lent by the relay, not by the object's owner. */
    check(stats,
          xfer_buffer_borrow(&a, relay, BUFFER_BORROW_READ, &a_to_relay) == 0 &&
              xfer_buffer_reborrow(&a_to_relay, other, BUFFER_BORROW_READ, &relay_to_other) == 0,
          "check_lent: a lends to a relay, which reborrows on");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, other, relay, BUFFER_BORROW_READ, NULL) ==
              WASMOS_ERR_NONE,
          "check_lent: the reborrow's lender is the relay");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, other, 90u, BUFFER_BORROW_READ, NULL) ==
              WASMOS_ERR_XFER_BUFFER_NOT_LENDER,
          "check_lent: the owner is not the reborrow's lender");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, server, 0u, BUFFER_BORROW_READ, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT &&
              xfer_buffer_check_lent(a.buffer.buffer_id, 0u, 90u, BUFFER_BORROW_READ, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT,
          "check_lent: a zero context");
    check(stats,
          xfer_buffer_check_lent(a.buffer.buffer_id, server, 90u, 0u, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS &&
              xfer_buffer_check_lent(a.buffer.buffer_id, server, 90u, 0x4u, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS,
          "check_lent: no rights, or an unknown one");
    check(stats,
          xfer_buffer_unborrow(&a_to_server) == 0 &&
              xfer_buffer_check_lent(a.buffer.buffer_id, server, 90u, BUFFER_BORROW_READ, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "check_lent: an unborrowed grant no longer counts");
    uint32_t a_id = a.buffer.buffer_id;
    check(stats,
          xfer_buffer_release_owned(&a) == 0 && xfer_buffer_release_owned(&b) == 0,
          "check_lent: owners release");
    check(stats,
          xfer_buffer_check_lent(a_id, other, relay, BUFFER_BORROW_READ, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_NOT_FOUND &&
              xfer_buffer_check_lent(0u, other, relay, BUFFER_BORROW_READ, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "check_lent: a released or never-issued buffer");
}

/* Pages the platform stub has pinned so far (stubs_xfer_buffer_platform.c). */
extern uint64_t g_stub_pinned_pages;

/* Every buffer id the revoke hook was handed, in order. */
static uint32_t g_revoked[8];
static uint32_t g_revoked_count;

static void record_revoked(uint32_t buffer_id) {
    if (g_revoked_count < sizeof(g_revoked) / sizeof(g_revoked[0])) {
        g_revoked[g_revoked_count] = buffer_id;
    }
    g_revoked_count++;
}

/* A CPU mapping is authorized and pinned in one step, and every way it can lose
 * its authority -- release, ownership transfer, unborrow, context teardown --
 * tells the revoke hook which object to re-check, after which the authority
 * check answers 0 for good.
 * Regression: #440 -- a release left the owner's mapping on frames the
 * allocator handed to the next acquirer; nothing told the runtime to detach. */
static void test_cpu_mapping_authority_and_revoke_hook(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_cpu_window_t win = {0};

    xfer_buffer_set_revoke_hook(record_revoked);
    g_revoked_count = 0;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 90u, 5000u, &owner) == 0,
          "cpu: setup owner object");
    const uint32_t id = owner.buffer.buffer_id;
    uint64_t pinned = g_stub_pinned_pages;
    check(stats,
          xfer_buffer_cpu_pin(id, 0u, 90u, &win) == WASMOS_ERR_NONE &&
              win.phys_base == xfer_buffer_object_phys(&owner.buffer) &&
              win.rights == (BUFFER_BORROW_READ | BUFFER_BORROW_WRITE),
          "cpu: the owner pins its object with read/write rights");
    const uint32_t epoch = win.owner_epoch;
    check(
        stats, g_stub_pinned_pages - pinned == 2u, "cpu: the pin covers every page of the object");
    pinned = g_stub_pinned_pages;
    check(stats,
          xfer_buffer_cpu_pin(id, 0u, 91u, &win) == WASMOS_ERR_XFER_BUFFER_NOT_OWNER &&
              g_stub_pinned_pages == pinned,
          "cpu: a non-owner cannot pin as owner, and nothing is pinned");
    check(stats,
          xfer_buffer_cpu_pin(id, 0u, 90u, NULL) == WASMOS_ERR_XFER_BUFFER_NULL_ARG,
          "cpu: a NULL out is refused");

    check(stats,
          xfer_buffer_borrow(&owner, 91u, BUFFER_BORROW_READ, &borrow) == 0,
          "cpu: setup read borrow");
    check(stats,
          xfer_buffer_cpu_pin(id, borrow.borrow_id, 91u, &win) == WASMOS_ERR_NONE &&
              win.rights == BUFFER_BORROW_READ,
          "cpu: the borrower pins through its borrow with the borrow's rights");
    check(stats,
          xfer_buffer_cpu_pin(id, borrow.borrow_id, 92u, &win) ==
              WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW,
          "cpu: a context that does not hold the borrow cannot use it");
    check(stats,
          xfer_buffer_cpu_authorized(id, borrow.borrow_id, 0u, 91u) == 1,
          "cpu: the borrow mapping is authorized while the borrow is active");

    check(stats, xfer_buffer_unborrow(&borrow) == 0, "cpu: the lender unborrows");
    check(stats,
          g_revoked_count == 1u && g_revoked[0] == id,
          "cpu: unborrow tells the hook which object to re-check");
    check(stats,
          xfer_buffer_cpu_authorized(id, borrow.borrow_id, 0u, 91u) == 0 &&
              xfer_buffer_cpu_authorized(id, 0u, epoch, 90u) == 1,
          "cpu: unborrow ends the borrow mapping's authority, not the owner's");

    check(stats,
          xfer_buffer_transfer_ownership(&owner, 93u) == 0,
          "cpu: ownership moves to another context");
    check(stats,
          g_revoked_count == 2u && g_revoked[1] == id &&
              xfer_buffer_cpu_authorized(id, 0u, epoch, 90u) == 0 &&
              xfer_buffer_cpu_authorized(id, 0u, epoch + 1u, 93u) == 1,
          "cpu: a transfer ends the previous owner's authority and tells the hook");

    xfer_buffer_owner_t moved = {owner.buffer, 93u};
    check(stats, xfer_buffer_release_owned(&moved) == 0, "cpu: the new owner releases");
    check(stats,
          g_revoked_count == 3u && g_revoked[2] == id &&
              xfer_buffer_cpu_authorized(id, 0u, epoch + 1u, 93u) == 0,
          "cpu: a release ends the owner mapping's authority and tells the hook");
    check(stats,
          xfer_buffer_cpu_pin(id, 0u, 93u, &win) == WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "cpu: a released object can no longer be pinned");

    check(stats,
          xfer_buffer_release_owned(&moved) != 0 && g_revoked_count == 3u,
          "cpu: a refused release does not call the hook");

    /* Regression: an owner window outlived a transfer away and back when both
     * transfers completed before the first revoke hook ran: the owner check
     * alone saw the original owner again. */
    xfer_buffer_owner_t a = {0};
    xfer_buffer_cpu_window_t a_win = {0};
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 95u, 64u, &a) == 0 &&
              xfer_buffer_cpu_pin(a.buffer.buffer_id, 0u, 95u, &a_win) == WASMOS_ERR_NONE,
          "cpu: setup an owner window for the round trip");
    xfer_buffer_owner_t b = {a.buffer, 96u};
    check(stats,
          xfer_buffer_transfer_ownership(&a, 96u) == 0 &&
              xfer_buffer_transfer_ownership(&b, 95u) == 0,
          "cpu: ownership goes away and comes back");
    check(stats,
          xfer_buffer_cpu_authorized(a.buffer.buffer_id, 0u, a_win.owner_epoch, 95u) == 0,
          "cpu: a window from before the round trip is not the owner's any more");
    xfer_buffer_cpu_window_t again = {0};
    check(stats,
          xfer_buffer_cpu_pin(a.buffer.buffer_id, 0u, 95u, &again) == WASMOS_ERR_NONE &&
              xfer_buffer_cpu_authorized(a.buffer.buffer_id, 0u, again.owner_epoch, 95u) == 1,
          "cpu: a window mapped after the round trip is");
    check(stats, xfer_buffer_release_owned(&a) == 0, "cpu: release the round-trip object");

    g_revoked_count = 0;
    xfer_buffer_drop_context(94u);
    check(stats,
          g_revoked_count == 1u && g_revoked[0] == 0u,
          "cpu: a context teardown asks the hook to re-check every object");

    xfer_buffer_set_revoke_hook(NULL);
}

/* Frame references and double-free tally kept by the platform stub
 * (stubs_xfer_buffer_platform.c). */
extern uint64_t g_stub_pfa_violations;
uint32_t stub_pfa_refcount(uint64_t phys);

/* A borrow-side DMA mapping holds the frames the device is programmed with
 * until its mapper unmaps it, whatever happens to the borrow tree above it:
 *  - an upstream unborrow that would cascade through a reborrow whose DMA is
 *    mapped is refused (docs/architecture/12-dma-transfers.md: a borrow cannot
 *    be unborrowed while its DMA is mapped);
 *  - an owner release, the owner's exit and an intermediate lender's exit end
 *    the borrows at once, but the mapped frames stay allocated until the mapper
 *    unmaps, and are freed by that unmap, once;
 *  - the mapper's own exit, with nothing reporting its device quiesced, leaves
 *    the frames allocated and the mapping unreachable.
 * Regression: #850 -- the cascade cleared dma_active on every revoked borrow
 * and release freed the backing, so a client that released or exited while a
 * block driver's zero-copy transfer was on the device had the device write
 * into frames the allocator had already handed to someone else. */
static void test_borrow_dma_holds_frames(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t up = {0};
    xfer_buffer_borrow_t down = {0};
    xfer_buffer_borrow_t fetched = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    xfer_buffer_dma_mapping_t current = {0};
    uint64_t phys = 0;
    uint64_t violations = 0;
    uint64_t orphaned = 0;

    /* Upstream unborrow while a downstream reborrow's DMA is mapped. */
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 850u, 8192u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 851u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &up) ==
                  0 &&
              xfer_buffer_reborrow(&up, 852u, BUFFER_BORROW_WRITE, &down) == 0,
          "#850 unborrow: setup owner -> relay -> driver chain");
    phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats,
          xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
          "#850 unborrow: the driver maps its reborrow for DMA");
    check(stats,
          xfer_buffer_unborrow(&up) == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED,
          "#850 unborrow: an upstream unborrow is refused while a downstream DMA is mapped");
    check(stats,
          xfer_buffer_get_borrowed(down.borrow_id, 852u, &fetched, &current) == 0 &&
              current.active == 1u &&
              xfer_buffer_can_access(&owner.buffer, 851u, BUFFER_BORROW_READ),
          "#850 unborrow: the refused unborrow leaves both borrows and the mapping in place");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0 && xfer_buffer_unborrow(&up) == 0 &&
              xfer_buffer_release_owned(&owner) == 0,
          "#850 unborrow: unmap, unborrow and release succeed in order");
    check(stats,
          stub_pfa_refcount(phys) == 0u && stub_pfa_refcount(phys + 4096u) == 0u,
          "#850 unborrow: every frame is free once the object is released");

    /* Owner release while a borrow's DMA is mapped. */
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 853u, 8192u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 854u, BUFFER_BORROW_WRITE, &down) == 0 &&
              xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) ==
                  0,
          "#850 release: setup a borrow mapped for DMA");
    phys = xfer_buffer_object_phys(&owner.buffer);
    violations = g_stub_pfa_violations;
    orphaned = xfer_buffer_dma_orphaned_pages();
    check(stats,
          xfer_buffer_release_owned(&owner) == 0,
          "#850 release: the owner's release is not held back by the borrower's DMA");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 854u, BUFFER_BORROW_WRITE),
          "#850 release: the release ends the borrow");
    check(stats,
          stub_pfa_refcount(phys) == 1u,
          "#850 release: the frame the device may still write stays allocated");
    check(stats,
          xfer_buffer_dma_orphaned_pages() == orphaned + 1u,
          "#850 release: the frame is counted as held only by a DMA mapping");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0,
          "#850 release: the mapper unmaps its window after the release");
    check(stats,
          stub_pfa_refcount(phys) == 0u && stub_pfa_refcount(phys + 4096u) == 0u &&
              g_stub_pfa_violations == violations && xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 release: the unmap frees the frames, exactly once, and uncounts them");

    /* The owner's exit while a reborrow's DMA is mapped. */
    check(
        stats,
        xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 855u, 8192u, &owner) == 0 &&
            xfer_buffer_borrow(&owner, 856u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &up) == 0 &&
            xfer_buffer_reborrow(&up, 857u, BUFFER_BORROW_WRITE, &down) == 0 &&
            xfer_buffer_dma_map_borrow(&down, 4096u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) ==
                0,
        "#850 owner exit: setup a reborrow mapped for DMA over the second page");
    phys = xfer_buffer_object_phys(&owner.buffer);
    violations = g_stub_pfa_violations;
    orphaned = xfer_buffer_dma_orphaned_pages();
    xfer_buffer_drop_context(855u);
    check(stats,
          stub_pfa_refcount(phys + 4096u) == 1u &&
              xfer_buffer_dma_orphaned_pages() == orphaned + 1u,
          "#850 owner exit: the mapped frame outlives the owner, counted as orphaned");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0 && stub_pfa_refcount(phys) == 0u &&
              stub_pfa_refcount(phys + 4096u) == 0u && g_stub_pfa_violations == violations &&
              xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 owner exit: the mapper's unmap frees it, exactly once, and uncounts it");

    /* An intermediate lender's exit, then the owner's release. */
    check(
        stats,
        xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 858u, 4096u, &owner) == 0 &&
            xfer_buffer_borrow(&owner, 859u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &up) == 0 &&
            xfer_buffer_reborrow(&up, 860u, BUFFER_BORROW_WRITE, &down) == 0 &&
            xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
        "#850 relay exit: setup owner -> relay -> driver chain mapped for DMA");
    phys = xfer_buffer_object_phys(&owner.buffer);
    violations = g_stub_pfa_violations;
    orphaned = xfer_buffer_dma_orphaned_pages();
    xfer_buffer_drop_context(859u);
    check(stats,
          xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 relay exit: the owner still holds the frame, so nothing is orphaned yet");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 1u &&
              xfer_buffer_dma_orphaned_pages() == orphaned + 1u,
          "#850 relay exit: the mapped frame outlives the relay and the owner's release");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0 && stub_pfa_refcount(phys) == 0u &&
              g_stub_pfa_violations == violations && xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 relay exit: the mapper's unmap frees it, exactly once, and uncounts it");

    /* The mapper's exit with nothing reporting its device quiesced. */
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 861u, 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 862u, BUFFER_BORROW_WRITE, &down) == 0 &&
              xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) ==
                  0,
          "#850 mapper exit: setup a borrow mapped for DMA");
    phys = xfer_buffer_object_phys(&owner.buffer);
    orphaned = xfer_buffer_dma_orphaned_pages();
    xfer_buffer_drop_context(862u);
    check(stats,
          xfer_buffer_dma_orphaned_pages() == orphaned + 1u,
          "#850 mapper exit: the stranded mapping's frame is counted");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 1u,
          "#850 mapper exit: an unquiesced mapper's frame stays allocated past the release");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) != 0 &&
              xfer_buffer_dma_unmap_borrow(down.borrow_id, 862u) != 0 &&
              stub_pfa_refcount(phys) == 1u && xfer_buffer_dma_orphaned_pages() == orphaned + 1u,
          "#850 mapper exit: the dead mapper's window cannot be unmapped by anyone");
}

/* The unborrow refusal reaches any depth: with owner -> A -> B -> C and C's
 * borrow mapped, the owner's unborrow of A, A's unborrow of B and B's unborrow
 * of C are all refused, and all succeed once C's mapper unmaps.
 * Regression: #850 -- only the named borrow's own mapping was checked. */
static void test_borrow_dma_deep_chain_unborrow_refused(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t a = {0};
    xfer_buffer_borrow_t b = {0};
    xfer_buffer_borrow_t c = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    const uint32_t rw = BUFFER_BORROW_READ | BUFFER_BORROW_WRITE;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 890u, 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 891u, rw, &a) == 0 &&
              xfer_buffer_reborrow(&a, 892u, rw, &b) == 0 &&
              xfer_buffer_reborrow(&b, 893u, BUFFER_BORROW_WRITE, &c) == 0 &&
              xfer_buffer_dma_map_borrow(&c, 0u, 512u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
          "#850 deep chain: owner -> A -> B -> C, C mapped");
    const uint64_t phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats,
          xfer_buffer_unborrow(&a) == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED &&
              xfer_buffer_unborrow(&b) == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED &&
              xfer_buffer_unborrow(&c) == WASMOS_ERR_XFER_BUFFER_DMA_MAPPED,
          "#850 deep chain: every unborrow above the mapping is refused");
    check(stats,
          xfer_buffer_can_access(&owner.buffer, 891u, BUFFER_BORROW_READ) &&
              xfer_buffer_can_access(&owner.buffer, 892u, BUFFER_BORROW_READ) &&
              xfer_buffer_can_access(&owner.buffer, 893u, BUFFER_BORROW_WRITE),
          "#850 deep chain: the whole chain survives the refusals");
    check(stats,
          xfer_buffer_dma_unmap(&mapping) == 0 && xfer_buffer_unborrow(&a) == 0 &&
              !xfer_buffer_can_access(&owner.buffer, 893u, BUFFER_BORROW_WRITE),
          "#850 deep chain: after the unmap the owner's unborrow of A revokes down to C");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 0u,
          "#850 deep chain: the release frees the frame");
}

/* A mapping handle names one mapping, not the borrow it sits on: once the
 * borrower unmapped it and mapped the borrow again, unmapping through the old
 * handle is refused and the new mapping keeps its frame.
 * Regression: #850 -- hostcall_dma_map_borrow undoes a refused map through the
 * handle it got, which named the mapping by borrow id alone, so a sibling
 * thread's unmap and remap in between had its newer mapping ended and, after
 * an owner release, its frames freed under the device. */
static void test_borrow_dma_stale_mapping_handle(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t down = {0};
    xfer_buffer_borrow_t fetched = {0};
    xfer_buffer_dma_mapping_t first = {0};
    xfer_buffer_dma_mapping_t second = {0};
    xfer_buffer_dma_mapping_t current = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 895u, 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 896u, BUFFER_BORROW_WRITE, &down) == 0 &&
              xfer_buffer_dma_map_borrow(&down, 0u, 512u, WASMOS_DMA_DIR_FROM_DEVICE, &first) == 0,
          "#850 stale handle: setup a mapped borrow");
    const uint64_t phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats,
          xfer_buffer_get_borrowed(down.borrow_id, 896u, &fetched, &current) == 0 &&
              xfer_buffer_dma_unmap(&current) == 0 &&
              xfer_buffer_dma_map_borrow(&down, 0u, 512u, WASMOS_DMA_DIR_FROM_DEVICE, &second) == 0,
          "#850 stale handle: the borrower unmaps and maps the borrow again");
    check(stats,
          xfer_buffer_dma_unmap(&first) == WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING,
          "#850 stale handle: unmapping through the first handle is refused");
    check(stats,
          xfer_buffer_get_borrowed(down.borrow_id, 896u, &fetched, &current) == 0 &&
              current.active == 1u && stub_pfa_refcount(phys) == 2u,
          "#850 stale handle: the second mapping and its frame reference survive");
    check(stats,
          xfer_buffer_dma_unmap(&second) == 0 && xfer_buffer_unborrow(&down) == 0 &&
              xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 0u,
          "#850 stale handle: the second handle unmaps; the release frees the frame");
}

void stub_pfa_set_refcount(uint64_t phys, uint32_t count);

/* A mapping holds a reference on every frame it covers or on none: a frame in
 * the middle of the range whose count is saturated refuses the map with
 * FRAME_REFS, and the references taken on the frames before it are dropped
 * again.
 * Regression: #850 -- the pin stopped at the saturated frame but the mapping
 * recorded the whole range, so its unmap dropped references it never took and
 * could free frames the owner still held. */
static void test_borrow_dma_partial_pin_refused(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t down = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    const uint64_t orphaned = xfer_buffer_dma_orphaned_pages();
    const uint64_t violations = g_stub_pfa_violations;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 880u, 3u * 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 881u, BUFFER_BORROW_WRITE, &down) == 0,
          "#850 partial pin: setup a three-page object and a borrow");
    const uint64_t phys = xfer_buffer_object_phys(&owner.buffer);
    stub_pfa_set_refcount(phys + 4096u, 254u);
    check(stats,
          xfer_buffer_dma_map_borrow(&down, 0u, 3u * 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) ==
              WASMOS_ERR_XFER_BUFFER_FRAME_REFS,
          "#850 partial pin: a saturated frame mid-range refuses the map");
    check(stats,
          stub_pfa_refcount(phys) == 1u && stub_pfa_refcount(phys + 4096u) == 254u &&
              stub_pfa_refcount(phys + 8192u) == 1u,
          "#850 partial pin: no frame keeps a reference from the refused map");
    check(stats,
          xfer_buffer_unborrow(&down) == 0,
          "#850 partial pin: nothing is mapped, so the borrow unborrows");
    stub_pfa_set_refcount(phys + 4096u, 1u);
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 0u &&
              stub_pfa_refcount(phys + 4096u) == 0u && stub_pfa_refcount(phys + 8192u) == 0u &&
              g_stub_pfa_violations == violations && xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 partial pin: the release frees every frame, once");
}

/* The two ways a mapper ends a mapping whose borrow may already be gone: the
 * dma_unmap_borrow host call's xfer_buffer_dma_unmap_borrow, authorized by the
 * borrower's context, and the reap of a mapper whose device was quiesced
 * (xfer_buffer_dma_release_context). Both drop the mapping's frame reference,
 * so the frames go back once nothing else holds them.
 * Regression: #850 -- the host call resolved the mapping through the borrow,
 * so once a release revoked the borrow the mapper could no longer unmap. */
static void test_borrow_dma_unmap_after_revoke(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t down = {0};
    xfer_buffer_dma_mapping_t mapping = {0};
    uint64_t phys = 0;
    const uint64_t orphaned = xfer_buffer_dma_orphaned_pages();
    const uint64_t violations = g_stub_pfa_violations;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 870u, 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 871u, BUFFER_BORROW_WRITE, &down) == 0,
          "#850 unmap_borrow: setup a borrow");
    phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats,
          xfer_buffer_dma_unmap_borrow(down.borrow_id, 871u) ==
              WASMOS_ERR_XFER_BUFFER_INACTIVE_MAPPING,
          "#850 unmap_borrow: a borrow with nothing mapped");
    check(stats,
          xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0 &&
              xfer_buffer_release_owned(&owner) == 0,
          "#850 unmap_borrow: map, then the owner releases");
    check(stats,
          xfer_buffer_dma_unmap_borrow(down.borrow_id, 872u) == WASMOS_ERR_XFER_BUFFER_NO_ACCESS &&
              xfer_buffer_dma_unmap_borrow(down.borrow_id, 0u) ==
                  WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT &&
              stub_pfa_refcount(phys) == 1u,
          "#850 unmap_borrow: only the borrower ends the mapping");
    check(stats,
          xfer_buffer_dma_unmap_borrow(down.borrow_id, 871u) == WASMOS_ERR_NONE &&
              stub_pfa_refcount(phys) == 0u && xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 unmap_borrow: the borrower ends it after the release; the frame is free");
    check(stats,
          xfer_buffer_dma_unmap_borrow(down.borrow_id, 871u) ==
                  WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW &&
              xfer_buffer_dma_unmap(&mapping) != 0,
          "#850 unmap_borrow: a second unmap, by either path, is refused");

    /* A mapper reaped with its device quiesced, owner still holding. */
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 873u, 4096u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 874u, BUFFER_BORROW_WRITE, &down) == 0 &&
              xfer_buffer_dma_map_borrow(&down, 0u, 4096u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) ==
                  0,
          "#850 quiesced reap: setup a borrow mapped for DMA");
    phys = xfer_buffer_object_phys(&owner.buffer);
    xfer_buffer_dma_release_context(874u);
    xfer_buffer_drop_context(874u);
    check(stats,
          stub_pfa_refcount(phys) == 1u && xfer_buffer_dma_orphaned_pages() == orphaned,
          "#850 quiesced reap: the mapping's reference goes, the owner's stays");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 0u,
          "#850 quiesced reap: the owner's release frees the frame");

    /* A mapper reaped with its device quiesced after the owner released. */
    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 875u, 8192u, &owner) == 0 &&
              xfer_buffer_borrow(&owner, 876u, BUFFER_BORROW_WRITE, &down) == 0 &&
              xfer_buffer_dma_map_borrow(
                  &down, 100u, 8000u, WASMOS_DMA_DIR_FROM_DEVICE, &mapping) == 0,
          "#850 quiesced reap after release: setup a mapping over both pages");
    phys = xfer_buffer_object_phys(&owner.buffer);
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && stub_pfa_refcount(phys) == 1u &&
              stub_pfa_refcount(phys + 4096u) == 1u &&
              xfer_buffer_dma_orphaned_pages() == orphaned + 2u,
          "#850 quiesced reap after release: both mapped frames outlive the release");
    xfer_buffer_dma_release_context(876u);
    xfer_buffer_drop_context(876u);
    check(stats,
          stub_pfa_refcount(phys) == 0u && stub_pfa_refcount(phys + 4096u) == 0u &&
              xfer_buffer_dma_orphaned_pages() == orphaned && g_stub_pfa_violations == violations,
          "#850 quiesced reap after release: the reap frees them, exactly once");
}

/* What the copy seam (xfer_buffer_test_copy_seam) does between a copy's
 * resolve and the copy: nothing, the owner's release, or the owner's exit. */
typedef enum {
    COPY_SEAM_NONE,
    COPY_SEAM_RELEASE,
    COPY_SEAM_OWNER_EXIT,
} copy_seam_action_t;

#define COPY_OBJECT_PAGES 4u
/* Page size, as a size_t so offsets built from it never widen an int product. */
#define COPY_PAGE ((size_t)4096u)

static copy_seam_action_t g_copy_seam_action;
static xfer_buffer_owner_t g_copy_seam_owner;
static uint32_t g_copy_seam_runs;
/* Physical base of the object under copy: g_copy_backing stands in for its
 * frames. */
static uint64_t g_copy_object_phys;
static uint8_t g_copy_backing[COPY_OBJECT_PAGES * 4096u];
/* Set when the copy reaches the frames: 1 when every page of the copied
 * range carried a reference at that moment, and each object page's count. */
static int g_copy_frames_live;
static uint32_t g_copy_refcounts[COPY_OBJECT_PAGES];

void xfer_buffer_test_copy_seam(void) {
    g_copy_seam_runs++;
    if (g_copy_seam_action == COPY_SEAM_RELEASE) {
        (void)xfer_buffer_release_owned(&g_copy_seam_owner);
    } else if (g_copy_seam_action == COPY_SEAM_OWNER_EXIT) {
        xfer_buffer_drop_context(g_copy_seam_owner.owner_context_id);
    }
    g_copy_seam_action = COPY_SEAM_NONE;
}

void* xfer_buffer_test_phys_ptr(uint64_t phys, uint32_t len) {
    g_copy_frames_live = 1;
    for (uint64_t page = phys & ~0xFFFull; page < phys + len; page += 4096u) {
        if (stub_pfa_refcount(page) == 0u) {
            g_copy_frames_live = 0;
        }
    }
    for (uint32_t i = 0; i < COPY_OBJECT_PAGES; i++) {
        g_copy_refcounts[i] = stub_pfa_refcount(g_copy_object_phys + (uint64_t)i * 4096u);
    }
    if (phys < g_copy_object_phys || phys - g_copy_object_phys + len > sizeof(g_copy_backing)) {
        printf("[fail] copy seam: copy outside the object under test\n");
        return g_copy_backing;
    }
    return g_copy_backing + (phys - g_copy_object_phys);
}

/* Calls of copy_resolve so far, and a release copy_resolve runs before it
 * answers when g_copy_resolve_releases is set. */
static uint32_t g_copy_resolve_calls;
static int g_copy_resolve_releases;

/* xfer_buffer_copy_resolve_t: the kernel side is `arg` itself. */
static void* copy_resolve(void* arg, uint32_t len) {
    (void)len;
    g_copy_resolve_calls++;
    if (g_copy_resolve_releases) {
        g_copy_resolve_releases = 0;
        (void)xfer_buffer_release_owned(&g_copy_seam_owner);
    }
    return arg;
}

/* Acquires a COPY_OBJECT_PAGES object for `owner_ctx`, lends it to
 * `borrower_ctx` with `flags` and points the copy seam at it. */
static int copy_setup(uint32_t owner_ctx, uint32_t borrower_ctx, uint32_t flags,
                      xfer_buffer_owner_t* owner) {
    xfer_buffer_borrow_t borrow = {0};

    if (xfer_buffer_acquire(BUFFER_KIND_TRANSFER, owner_ctx, COPY_OBJECT_PAGES * 4096u, owner) !=
        0) {
        return 0;
    }
    if (borrower_ctx != 0u && xfer_buffer_borrow(owner, borrower_ctx, flags, &borrow) != 0) {
        return 0;
    }
    g_copy_seam_owner = *owner;
    g_copy_object_phys = xfer_buffer_object_phys(&owner->buffer);
    for (uint32_t i = 0; i < sizeof(g_copy_backing); i++) {
        g_copy_backing[i] = (uint8_t)(i * 7u + 3u);
    }
    g_copy_frames_live = -1;
    return g_copy_object_phys != 0u;
}

/* 1 when every page of the object at `phys` is free again. */
static int copy_object_freed(uint64_t phys) {
    for (uint32_t i = 0; i < COPY_OBJECT_PAGES; i++) {
        if (stub_pfa_refcount(phys + (uint64_t)i * 4096u) != 0u) {
            return 0;
        }
    }
    return 1;
}

/* A copy holds the frames it copies through from its resolve to its end: an
 * owner that releases the object, or exits, while a borrower's copy is
 * between the two leaves the frames allocated until the copy ends, and the
 * copy's end frees them, once.
 * Regression: #848 -- xfer_buffer_read/write resolved the object's physical
 * base and copied through the physmap without a frame reference, so a release
 * or an owner exit on another CPU freed the frames mid-copy and the copy read
 * or wrote frames the allocator had handed out again. */
static void test_copy_holds_frames(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    uint8_t out[4096];
    uint8_t in[4096];
    uint64_t phys = 0;
    uint64_t violations = 0;

    /* A borrower reads while the owner releases. */
    check(stats,
          copy_setup(960u, 961u, BUFFER_BORROW_READ, &owner),
          "#848 read/release: setup a borrow with READ");
    phys = g_copy_object_phys;
    violations = g_stub_pfa_violations;
    g_copy_seam_action = COPY_SEAM_RELEASE;
    check(stats,
          xfer_buffer_copy_out(owner.buffer.buffer_id, 961u, 4096 + 16, 4096, copy_resolve, out) ==
              WASMOS_ERR_NONE,
          "#848 read/release: the copy resolved before the release completes");
    check(stats,
          g_copy_frames_live == 1,
          "#848 read/release: every frame read is still allocated when the copy reads it");
    check(stats,
          memcmp(out, g_copy_backing + COPY_PAGE + 16u, sizeof(out)) == 0,
          "#848 read/release: the copy reads the range it named");
    check(stats,
          !xfer_buffer_can_access(&owner.buffer, 961u, BUFFER_BORROW_READ),
          "#848 read/release: the release ended the borrow");
    check(stats,
          copy_object_freed(phys) && g_stub_pfa_violations == violations,
          "#848 read/release: the copy's end frees every frame, once");

    /* A borrower writes while the owner exits. */
    check(stats,
          copy_setup(962u, 963u, BUFFER_BORROW_WRITE, &owner),
          "#848 write/exit: setup a borrow with WRITE");
    phys = g_copy_object_phys;
    violations = g_stub_pfa_violations;
    memset(in, 0xA5, sizeof(in));
    g_copy_seam_action = COPY_SEAM_OWNER_EXIT;
    check(stats,
          xfer_buffer_copy_in(owner.buffer.buffer_id, 963u, 3 * 4096, 4096, copy_resolve, in) ==
              WASMOS_ERR_NONE,
          "#848 write/exit: the copy resolved before the exit completes");
    check(stats,
          g_copy_frames_live == 1,
          "#848 write/exit: every frame written is still allocated when the copy writes it");
    check(stats,
          memcmp(g_copy_backing + 3u * COPY_PAGE, in, sizeof(in)) == 0,
          "#848 write/exit: the copy writes the range it named");
    check(stats,
          copy_object_freed(phys) && g_stub_pfa_violations == violations,
          "#848 write/exit: the copy's end frees every frame, once");

    /* The owner's own copy while another of its threads releases. */
    check(stats, copy_setup(964u, 0u, 0u, &owner), "#848 owner/release: setup an owned object");
    phys = g_copy_object_phys;
    violations = g_stub_pfa_violations;
    g_copy_seam_action = COPY_SEAM_RELEASE;
    check(stats,
          xfer_buffer_copy_in(owner.buffer.buffer_id, 964u, 0, 64, copy_resolve, in) ==
                  WASMOS_ERR_NONE &&
              g_copy_frames_live == 1,
          "#848 owner/release: the owner's frame is allocated when its copy writes it");
    check(stats,
          copy_object_freed(phys) && g_stub_pfa_violations == violations,
          "#848 owner/release: the copy's end frees every frame, once");
}

/* A copy references exactly the pages its range touches, one each, and drops
 * them at its end.
 * Regression: #848 -- the copy held no reference on any page. */
static void test_copy_pins_touched_pages(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    uint8_t out[4096];

    check(stats,
          copy_setup(966u, 967u, BUFFER_BORROW_READ, &owner),
          "#848 pin range: setup a four-page object and a borrow");
    const uint64_t pinned = g_stub_pinned_pages;
    check(stats,
          xfer_buffer_copy_out(owner.buffer.buffer_id, 967u, 4096 + 100, 4096, copy_resolve, out) ==
              WASMOS_ERR_NONE,
          "#848 pin range: a copy over the second and third page");
    check(stats,
          g_copy_refcounts[0] == 1u && g_copy_refcounts[1] == 2u && g_copy_refcounts[2] == 2u &&
              g_copy_refcounts[3] == 1u,
          "#848 pin range: during the copy only the pages it touches carry its reference");
    check(stats,
          g_stub_pinned_pages == pinned + 2u,
          "#848 pin range: the copy takes one reference per page it touches");
    check(stats,
          stub_pfa_refcount(g_copy_object_phys + 4096u) == 1u &&
              stub_pfa_refcount(g_copy_object_phys + 8192u) == 1u,
          "#848 pin range: the copy's end drops its references");
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && copy_object_freed(g_copy_object_phys),
          "#848 pin range: the release frees every frame");
}

/* A copy holds every page it touches or copies nothing: a page mid-range that
 * cannot take a reference refuses the copy with FRAME_REFS, and the references
 * taken on the pages before it are dropped again.
 * Regression: #848 -- the copy took no reference, so a page whose count could
 * not carry one was copied through anyway. */
static void test_copy_partial_pin_refused(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    uint8_t in[3u * COPY_PAGE];
    const uint64_t violations = g_stub_pfa_violations;

    check(stats,
          copy_setup(968u, 969u, BUFFER_BORROW_WRITE, &owner),
          "#848 partial pin: setup a four-page object and a borrow");
    const uint64_t phys = g_copy_object_phys;
    const uint32_t seam_runs = g_copy_seam_runs;
    stub_pfa_set_refcount(phys + 4096u, 254u);
    memset(in, 0x5A, sizeof(in));
    check(stats,
          xfer_buffer_copy_in(
              owner.buffer.buffer_id, 969u, 0, (int32_t)sizeof(in), copy_resolve, in) ==
              WASMOS_ERR_XFER_BUFFER_FRAME_REFS,
          "#848 partial pin: a saturated page mid-range refuses the copy");
    check(stats,
          g_copy_seam_runs == seam_runs && g_copy_backing[0] != 0x5A,
          "#848 partial pin: nothing is copied");
    check(stats,
          stub_pfa_refcount(phys) == 1u && stub_pfa_refcount(phys + 4096u) == 254u &&
              stub_pfa_refcount(phys + 8192u) == 1u,
          "#848 partial pin: no page keeps a reference from the refused copy");
    stub_pfa_set_refcount(phys + 4096u, 1u);
    check(stats,
          xfer_buffer_release_owned(&owner) == 0 && copy_object_freed(phys) &&
              g_stub_pfa_violations == violations,
          "#848 partial pin: the release frees every frame, once");
}

/* Who may copy, over what range, and what a refused copy reports. */
static void test_copy_contract(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    uint8_t buf[64];

    check(stats,
          copy_setup(970u, 971u, BUFFER_BORROW_READ, &owner),
          "copy: setup a borrow with READ only");
    const uint32_t id = owner.buffer.buffer_id;
    const uint64_t pinned = g_stub_pinned_pages;
    const uint32_t resolves = g_copy_resolve_calls;
    check(stats,
          xfer_buffer_copy_out(id, 0u, 0, 16, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT,
          "copy: context 0 is refused");
    check(stats,
          xfer_buffer_copy_out(0u, 970u, 0, 16, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "copy: buffer id 0 names no object");
    check(stats,
          xfer_buffer_copy_out(id, 972u, 0, 16, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "copy: a context holding no borrow is refused");
    check(stats,
          xfer_buffer_copy_in(id, 971u, 0, 16, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_NO_ACCESS,
          "copy: a borrower without WRITE may not write");
    check(stats,
          xfer_buffer_copy_out(
              id, 971u, (int32_t)(COPY_OBJECT_PAGES * 4096u) - 8, 16, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_RANGE,
          "copy: a range ending past the object is refused");
    check(stats,
          xfer_buffer_copy_out(id, 971u, 0, -1, copy_resolve, buf) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_SIZE,
          "copy: a negative length is refused");
    check(stats,
          g_copy_resolve_calls == resolves,
          "copy: a refused copy never resolves its kernel side (no guest memory is touched)");
    check(stats,
          xfer_buffer_copy_out(id, 971u, 0, 16, copy_resolve, NULL) ==
                  WASMOS_ERR_XFER_BUFFER_RANGE &&
              g_copy_resolve_calls == resolves + 1u,
          "copy: a kernel side the caller could not resolve is RANGE");
    check(stats,
          xfer_buffer_copy_out(id, 971u, 16, 0, copy_resolve, buf) == WASMOS_ERR_NONE,
          "copy: an empty copy succeeds");
    check(stats,
          xfer_buffer_copy_out(id, 971u, 16, 0, copy_resolve, NULL) == WASMOS_ERR_NONE,
          "copy: an empty copy succeeds whatever its kernel side would resolve to");
    check(stats,
          g_copy_resolve_calls == resolves + 1u,
          "copy: an empty copy resolves no kernel side");
    check(stats, g_stub_pinned_pages == pinned, "copy: a refused or empty copy takes no reference");
    check(stats,
          xfer_buffer_copy_out(id, 970u, 0, 16, copy_resolve, buf) == WASMOS_ERR_NONE &&
              memcmp(buf, g_copy_backing, 16) == 0,
          "copy: the owner reads");
    check(stats, xfer_buffer_release_owned(&owner) == 0, "copy: release");
    check(stats,
          xfer_buffer_copy_out(id, 970u, 0, 16, copy_resolve, buf) ==
                  WASMOS_ERR_XFER_BUFFER_NOT_FOUND &&
              xfer_buffer_copy_out(id, 971u, 0, 16, copy_resolve, buf) ==
                  WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "copy: a released object is gone for owner and borrower");
    check(stats,
          xfer_buffer_copy_out(id, 970u, 0, 16, NULL, buf) == WASMOS_ERR_XFER_BUFFER_NULL_ARG,
          "copy: a copy without a resolver is refused");

    /* The owner releases while the borrower's kernel side is being resolved:
     * the second check, the one the pin is taken under, refuses the copy. */
    check(stats,
          copy_setup(973u, 974u, BUFFER_BORROW_READ, &owner),
          "copy: setup for a release during the resolve");
    const uint64_t phys = g_copy_object_phys;
    const uint64_t violations = g_stub_pfa_violations;
    const uint32_t seam_runs = g_copy_seam_runs;
    const uint64_t pinned_before = g_stub_pinned_pages;
    g_copy_resolve_releases = 1;
    memset(buf, 0, sizeof(buf));
    check(stats,
          xfer_buffer_copy_out(owner.buffer.buffer_id, 974u, 0, 16, copy_resolve, buf) ==
                  WASMOS_ERR_XFER_BUFFER_NOT_FOUND &&
              g_copy_seam_runs == seam_runs && g_stub_pinned_pages == pinned_before && buf[0] == 0u,
          "copy: a release during the resolve refuses the copy; nothing is pinned or copied");
    check(stats,
          copy_object_freed(phys) && g_stub_pfa_violations == violations,
          "copy: the release during the resolve frees every frame, once");
}

/* xfer_buffer_borrow_size: the size behind a borrow its borrower holds, mapped
 * or not; every way the borrow is not the caller's is INACTIVE_BORROW
 * (docs/architecture/33-completion-ports.md, "Validation"). */
static void test_borrow_size(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    uint32_t size = 7u;

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 810u, 8192u, &owner) == 0,
          "borrow_size: owner acquires an object");
    check(stats,
          xfer_buffer_borrow(&owner, 811u, BUFFER_BORROW_READ, &borrow) == 0,
          "borrow_size: borrower is lent it");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 811u, &size) == WASMOS_ERR_NONE &&
              size == owner.buffer.size_bytes,
          "borrow_size: an unmapped borrow reports the object's size");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 812u, &size) ==
                  WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW &&
              size == 0u,
          "borrow_size: another context's borrow is INACTIVE_BORROW");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 810u, &size) ==
              WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW,
          "borrow_size: the lender is not the borrower");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 0u, &size) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_CONTEXT,
          "borrow_size: context zero is INVALID_CONTEXT");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 811u, 0) == WASMOS_ERR_XFER_BUFFER_NULL_ARG,
          "borrow_size: a NULL out param is NULL_ARG");
    check(stats, xfer_buffer_unborrow(&borrow) == 0, "borrow_size: the borrow ends");
    check(stats,
          xfer_buffer_borrow_size(borrow.borrow_id, 811u, &size) ==
              WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW,
          "borrow_size: an ended borrow is INACTIVE_BORROW");
    check(stats,
          xfer_buffer_borrow_size(0x7FFFFFF0u, 811u, &size) ==
              WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW,
          "borrow_size: an unknown borrow is INACTIVE_BORROW");
    check(stats, xfer_buffer_release_owned(&owner) == 0, "borrow_size: owner releases");
}

/* BUFFER_BORROW_OFFER is not a right: the registry refuses it as a flag, so
 * only the offer glue, which strips it, can lend with it, and a reborrow --
 * which no glue offers for -- is refused (docs/architecture/33-completion-ports.md,
 * "Other borrow paths"). */
static void test_offer_is_not_a_registry_right(test_stats_t* stats) {
    xfer_buffer_owner_t owner = {0};
    xfer_buffer_borrow_t borrow = {0};
    xfer_buffer_borrow_t sub = {0};

    check(stats,
          xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 820u, 4096u, &owner) == 0,
          "offer flag: owner acquires an object");
    check(stats,
          xfer_buffer_borrow(&owner, 821u, BUFFER_BORROW_READ | BUFFER_BORROW_OFFER, &borrow) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS,
          "offer flag: the registry's borrow refuses OFFER");
    check(stats,
          xfer_buffer_borrow(&owner, 821u, BUFFER_BORROW_READ | BUFFER_BORROW_WRITE, &borrow) == 0,
          "offer flag: a plain borrow is made");
    check(stats,
          xfer_buffer_reborrow(&borrow, 822u, BUFFER_BORROW_READ | BUFFER_BORROW_OFFER, &sub) ==
              WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS,
          "offer flag: a reborrow with OFFER is INVALID_FLAGS");
    check(stats, xfer_buffer_release_owned(&owner) == 0, "offer flag: owner releases");
}

int main(void) {
    test_stats_t stats = {0};

    test_acquire_validation(&stats);
    test_acquire_variable_size(&stats);
    test_acquire_zeroes_transfer_backing(&stats);
    test_acquire_capacity_semantics(&stats);
    test_object_phys(&stats);
    test_describe(&stats);
    test_get_borrowed(&stats);
    test_get_owned_and_release_owned_validation(&stats);
    test_get_release_extended(&stats);
    test_transfer_ownership_lifecycle(&stats);
    test_transfer_rejects_active_borrows(&stats);
    test_transfer_extended(&stats);
    test_borrow_validation_and_owner_access(&stats);
    test_borrow_rights_matrix(&stats);
    test_simultaneous_multi_handle_borrowing_core(&stats);
    test_simultaneous_multi_handle_borrowing_broker_pattern(&stats);
    test_borrow_rejects_released_object(&stats);
    test_can_access_matrix(&stats);
    test_same_object_matrix(&stats);
    test_framebuffer_borrow_policy(&stats);
    test_framebuffer_borrow_extended(&stats);
    test_reborrow_rules(&stats);
    test_reborrow_extended(&stats);
    test_release_owned_cascade_revokes_borrows(&stats);
    test_unborrow_lender_authority(&stats);
    test_check_lent(&stats);
    test_borrow_size(&stats);
    test_offer_is_not_a_registry_right(&stats);
    test_owner_side_dma_contract(&stats);
    test_owner_dma_extended(&stats);
    test_borrow_dma_contract(&stats);
    test_borrow_dma_extended(&stats);
    test_dma_sync_unmap_negatives(&stats);
    test_context_teardown_contract(&stats);
    test_context_teardown_extended(&stats);
    test_negative_handle_and_zero_context_cases(&stats);
    test_stale_handle_and_identity_cases(&stats);
    test_copy_range_contract(&stats);
    test_cpu_mapping_authority_and_revoke_hook(&stats);
    test_borrow_dma_holds_frames(&stats);
    test_borrow_dma_unmap_after_revoke(&stats);
    test_borrow_dma_partial_pin_refused(&stats);
    test_borrow_dma_deep_chain_unborrow_refused(&stats);
    test_borrow_dma_stale_mapping_handle(&stats);
    test_copy_contract(&stats);
    test_copy_holds_frames(&stats);
    test_copy_pins_touched_pages(&stats);
    test_copy_partial_pin_refused(&stats);

    printf("test_xfer_buffer_object: %u passed, %u failed\n", stats.passed, stats.failed);
    return stats.failed == 0 ? 0 : 1;
}
