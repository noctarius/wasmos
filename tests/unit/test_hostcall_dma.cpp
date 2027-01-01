/* test_hostcall_dma.cpp — the WARP DMA host-call shims (warp/link_dma.cpp).
 *
 * Regression: 2026-08-21-warp-dma-capability-bypass -- warp_dma_map_borrow
 * performed none of the capability checks, so a WARP guest holding any
 * transfer-buffer borrow could program a device to DMA in a direction it was
 * never granted, over an unbounded length, at a physical address outside every
 * window its manifest declared. dma_sync_borrow and dma_unmap_borrow skipped the
 * dma.buffer gate entirely, and neither validated its range or sync opcode.
 *
 * These shims are the last layer before a guest: they validate its arguments,
 * resolve its context, and decide whether the mapping is permitted. Every
 * scenario pins the value a guest observes for one call, so a missing check in
 * the bug above fails a row here.
 *
 * The policy side is real: the tests link the actual capability.c and policy.c,
 * so a denial is produced by the same table a driver spawn writes into. The
 * transfer-buffer layer is stubbed, because what is under test is the decision
 * and not the mapping -- a stub is what lets a scenario hand back a device
 * address outside the granted window, and observe whether the shim undid the
 * mapping on its way out.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "test_shuffle.h"

extern "C" {
#include "capability.h"
#include "hostcall_dma.h"
#include "physmap.h"
#include "process.h"
#include "wasmos_driver_abi.h"
#include "xfer_buffer.h"
}

#include "warp/link_dma.h"

static int g_failures;
static int g_checks;

/* ------------------------------------------------------------------ fixture */

/* Contexts a scenario draws on. CAPABLE holds dma.buffer with both directions,
 * a 4 KiB per-mapping budget and one window; NARROW holds it with TO_DEVICE
 * only, a 256-byte budget and a window that does not contain DEVICE_ADDR;
 * BARE holds no capability record at all. */
#define CTX_CAPABLE 42u
#define CTX_NARROW 43u
#define CTX_BARE 44u
#define CALLER_PID 7u

/* The stub's only live borrow. Any other id is reported as inactive, which is
 * what a forged or stale handle looks like to the real layer. */
#define LIVE_BORROW 5

/* Device address the stubbed mapping reports. Inside CTX_CAPABLE's window and
 * outside CTX_NARROW's, so the same call is permitted for one and refused for
 * the other on the range check alone. */
#define DEVICE_ADDR 0x10001000ull
#define CAPABLE_WINDOW_BASE 0x10000000ull
#define CAPABLE_WINDOW_LEN 0x00010000ull
#define NARROW_WINDOW_BASE 0x20000000ull
#define NARROW_WINDOW_LEN 0x00001000ull
#define CAPABLE_MAX_BYTES 4096u
#define NARROW_MAX_BYTES 256u

static process_t g_proc;
static int g_have_process = 1;

/* What the stubbed transfer-buffer layer reports and what it recorded. */
static uint64_t g_stub_device_addr = DEVICE_ADDR;
static int g_stub_map_rc = WASMOS_ERR_NONE;
static int g_stub_map_calls;
static int g_stub_unmap_calls;
static int g_stub_sync_calls;

extern "C" {

/* Process environment: one process, whose context the scenario chooses. */
uint32_t process_current_pid(void) {
    return g_have_process ? CALLER_PID : 0u;
}
process_t* process_get(uint32_t pid) {
    return (g_have_process && pid == CALLER_PID) ? &g_proc : nullptr;
}
process_t* process_find_by_context(uint32_t context_id) {
    return (g_have_process && context_id == g_proc.context_id) ? &g_proc : nullptr;
}

/* Referenced by policy.c's policy_require path only, which nothing here takes:
 * the DMA action is decided by policy_authorize, which never kills a process. */
void process_set_exit(process_t* proc, int32_t exit_status, uint32_t reason) {
    (void)proc;
    (void)exit_status;
    (void)reason;
}
void process_yield(process_run_result_t result) {
    (void)result;
}
void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

/* capability.c matches manifest capability names with this. The kernel's own
 * definition lives in libc.c beside its memcmp/strlen, which cannot be linked
 * into a host binary; the contract is in kernel/include/string.h -- 1 only when
 * the lengths match exactly, opposite polarity to strcmp. No kernel_str_ptr
 * rebasing here: a host test has no higher-half alias to rebase through. */
int str_eq_bytes(const uint8_t* bytes, size_t bytes_len, const char* lit) {
    size_t i = 0;
    if (!bytes || !lit) {
        return 0;
    }
    while (lit[i]) {
        if (i >= bytes_len || bytes[i] != (uint8_t)lit[i]) {
            return 0;
        }
        i++;
    }
    return i == bytes_len;
}

/* The transfer-buffer layer, stubbed. LIVE_BORROW resolves for whichever
 * context is current -- ownership of the borrow is not what these scenarios
 * vary, the capability is -- and every other id is inactive. The mapping is
 * synthetic: `active` and `device_addr` are what the shim goes on to check. */
int xfer_buffer_get_borrowed(uint32_t borrow_id, uint32_t context_id,
                             xfer_buffer_borrow_t* out_borrow,
                             xfer_buffer_dma_mapping_t* out_mapping) {
    if (borrow_id != (uint32_t)LIVE_BORROW) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    if (out_borrow) {
        memset(out_borrow, 0, sizeof(*out_borrow));
        out_borrow->borrower_context_id = context_id;
        out_borrow->borrow_id = borrow_id;
        out_borrow->flags = WASMOS_DMA_DIR_BIDIR;
    }
    if (out_mapping) {
        memset(out_mapping, 0, sizeof(*out_mapping));
        out_mapping->borrow_id = borrow_id;
        out_mapping->device_addr = g_stub_device_addr;
        out_mapping->attached_via_borrow = 1;
        out_mapping->active = 1;
    }
    return WASMOS_ERR_NONE;
}

int xfer_buffer_dma_map_borrow(const xfer_buffer_borrow_t* borrow, uint32_t offset, uint32_t length,
                               uint32_t direction_flags, xfer_buffer_dma_mapping_t* out_mapping) {
    (void)borrow;
    g_stub_map_calls++;
    if (g_stub_map_rc != WASMOS_ERR_NONE) {
        return g_stub_map_rc;
    }
    memset(out_mapping, 0, sizeof(*out_mapping));
    out_mapping->offset = offset;
    out_mapping->length = length;
    out_mapping->direction_flags = direction_flags;
    out_mapping->device_addr = g_stub_device_addr;
    out_mapping->attached_via_borrow = 1;
    out_mapping->active = 1;
    return WASMOS_ERR_NONE;
}

int xfer_buffer_dma_unmap(xfer_buffer_dma_mapping_t* mapping) {
    g_stub_unmap_calls++;
    if (mapping) {
        mapping->active = 0;
    }
    return WASMOS_ERR_NONE;
}

/* The mapper's unmap by borrow id: LIVE_BORROW is mapped, every other id names
 * nothing. */
int xfer_buffer_dma_unmap_borrow(uint32_t borrow_id, uint32_t context_id) {
    (void)context_id;
    if (borrow_id != (uint32_t)LIVE_BORROW) {
        return WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    }
    g_stub_unmap_calls++;
    return WASMOS_ERR_NONE;
}

int xfer_buffer_dma_sync(const xfer_buffer_dma_mapping_t* mapping, uint32_t offset,
                         uint32_t length) {
    (void)mapping;
    (void)offset;
    (void)length;
    g_stub_sync_calls++;
    return WASMOS_ERR_NONE;
}

} /* extern "C" */

/* Rebuilds the capability table and the stub's counters, so no scenario
 * inherits another's grants or observations. capability_init reseeds context 0
 * and drops every other record, which is what makes the grants below
 * repeatable. */
static void reset(void) {
    capability_init();

    memset(&g_proc, 0, sizeof(g_proc));
    g_proc.pid = CALLER_PID;
    g_proc.context_id = CTX_CAPABLE;
    g_proc.name = "dma-hostcall-test";
    g_have_process = 1;

    g_stub_device_addr = DEVICE_ADDR;
    g_stub_map_rc = WASMOS_ERR_NONE;
    g_stub_map_calls = 0;
    g_stub_unmap_calls = 0;
    g_stub_sync_calls = 0;

    const uint8_t dma_name[] = "dma.buffer";
    const uint32_t dma_name_len = (uint32_t)(sizeof(dma_name) - 1);
    const uint32_t cap_flags = 1u << CAP_DMA_BUFFER;

    wasmos_dma_window_t wide = {CAPABLE_WINDOW_BASE, CAPABLE_WINDOW_LEN};
    (void)capability_grant_name(CTX_CAPABLE, dma_name, dma_name_len, 1u);
    (void)capability_set_spawn_profile(CTX_CAPABLE,
                                       cap_flags,
                                       0,
                                       nullptr,
                                       0,
                                       nullptr,
                                       WASMOS_DMA_DIR_BIDIR,
                                       CAPABLE_MAX_BYTES,
                                       1,
                                       &wide);

    wasmos_dma_window_t narrow = {NARROW_WINDOW_BASE, NARROW_WINDOW_LEN};
    (void)capability_grant_name(CTX_NARROW, dma_name, dma_name_len, 1u);
    (void)capability_set_spawn_profile(CTX_NARROW,
                                       cap_flags,
                                       0,
                                       nullptr,
                                       0,
                                       nullptr,
                                       WASMOS_DMA_DIR_TO_DEVICE,
                                       NARROW_MAX_BYTES,
                                       1,
                                       &narrow);

    /* CTX_BARE is left absent on purpose: an unknown context is the deny-by-
     * default case, and capability_context_configured must stay false for it. */
}

/* Points the caller at `ctx` for the rest of the scenario. The shims resolve the
 * caller's context through process_get()->context_id, so this is the only place
 * that has to change -- there is no second copy to keep in step. */
static void use_context(uint32_t ctx) {
    g_proc.context_id = ctx;
}

/* ------------------------------------------------------------- adapters */

/* Each adapter calls one WARP shim with the guest's i32 arguments widened the
 * way the engine widens them, and returns the shim's result narrowed to i32 --
 * which is how a guest reads it. */
static int32_t wp_map(int32_t b, int32_t o, int32_t l, int32_t d) {
    return (int32_t)warp_dma_map_borrow(
        (uint32_t)b, (uint32_t)o, (uint32_t)l, (uint32_t)d, nullptr);
}
static int32_t wp_sync(int32_t b, int32_t o, int32_t l, int32_t op) {
    return (int32_t)warp_dma_sync_borrow(
        (uint32_t)b, (uint32_t)o, (uint32_t)l, (uint32_t)op, nullptr);
}
static int32_t wp_unmap(int32_t b) {
    return (int32_t)warp_dma_unmap_borrow((uint32_t)b, nullptr);
}

/* ------------------------------------------------------- scenario table */

/* A scenario returns one guest-observable value, asserted against `expect`.
 *
 * `note` records why a row's expectation is what it is. It is data only. */
struct Scenario {
    const char* what;
    int32_t expect;
    int32_t (*run)(void);
    const char* note;
};

/* -- map: argument validation ------------------------------------------- */

static int32_t s_map_negative_borrow(void) {
    return wp_map(-1, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
}
static int32_t s_map_negative_offset(void) {
    return wp_map(LIVE_BORROW, -16, 64, WASMOS_DMA_DIR_TO_DEVICE);
}
static int32_t s_map_zero_length(void) {
    return wp_map(LIVE_BORROW, 0, 0, WASMOS_DMA_DIR_TO_DEVICE);
}
static int32_t s_map_negative_direction(void) {
    return wp_map(LIVE_BORROW, 0, 64, -1);
}
static int32_t s_map_zero_direction(void) {
    return wp_map(LIVE_BORROW, 0, 64, 0);
}

/* -- map: the capability gate ------------------------------------------- */

static int32_t s_map_no_capability(void) {
    use_context(CTX_BARE);
    return wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
}
static int32_t s_map_no_process(void) {
    g_have_process = 0;
    int32_t rc = wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
    g_have_process = 1;
    return rc;
}
static int32_t s_map_direction_not_granted(void) {
    use_context(CTX_NARROW);
    return wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_FROM_DEVICE);
}
static int32_t s_map_direction_partly_granted(void) {
    use_context(CTX_NARROW);
    return wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_BIDIR);
}
static int32_t s_map_over_budget(void) {
    return wp_map(LIVE_BORROW, 0, (int32_t)CAPABLE_MAX_BYTES + 1, WASMOS_DMA_DIR_TO_DEVICE);
}
static int32_t s_map_at_budget(void) {
    int32_t rc = wp_map(LIVE_BORROW, 0, (int32_t)CAPABLE_MAX_BYTES, WASMOS_DMA_DIR_TO_DEVICE);
    return rc == (int32_t)DEVICE_ADDR ? 1 : rc;
}

/* -- map: the device-address window ------------------------------------- */

static int32_t s_map_address_outside_window(void) {
    use_context(CTX_NARROW);
    return wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
}
/* The refusal above must not leave the device programmed: a mapping that is
 * established and then refused has to be undone before the shim returns, or the
 * guest gets a live DMA window it was told it did not get. */
static int32_t s_map_outside_window_undoes_mapping(void) {
    use_context(CTX_NARROW);
    (void)wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
    return g_stub_unmap_calls;
}
static int32_t s_map_address_over_i32(void) {
    g_stub_device_addr = 0x80000000ull;
    wasmos_dma_window_t huge = {0x80000000ull, 0x1000ull};
    (void)capability_set_spawn_profile(CTX_CAPABLE,
                                       1u << CAP_DMA_BUFFER,
                                       0,
                                       nullptr,
                                       0,
                                       nullptr,
                                       WASMOS_DMA_DIR_BIDIR,
                                       CAPABLE_MAX_BYTES,
                                       1,
                                       &huge);
    return wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
}

/* -- map: the permitted case -------------------------------------------- */

static int32_t s_map_granted(void) {
    int32_t rc = wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
    return rc == (int32_t)DEVICE_ADDR ? 1 : rc;
}
static int32_t s_map_granted_keeps_mapping(void) {
    (void)wp_map(LIVE_BORROW, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
    return g_stub_unmap_calls;
}
static int32_t s_map_stale_borrow(void) {
    return wp_map(LIVE_BORROW + 1, 0, 64, WASMOS_DMA_DIR_TO_DEVICE);
}

/* -- sync --------------------------------------------------------------- */

static int32_t s_sync_no_capability(void) {
    use_context(CTX_BARE);
    return wp_sync(LIVE_BORROW, 0, 64, WASMOS_DMA_SYNC_TO_DEVICE);
}
static int32_t s_sync_no_capability_does_nothing(void) {
    use_context(CTX_BARE);
    (void)wp_sync(LIVE_BORROW, 0, 64, WASMOS_DMA_SYNC_TO_DEVICE);
    return g_stub_sync_calls;
}
static int32_t s_sync_negative_borrow(void) {
    return wp_sync(-1, 0, 64, WASMOS_DMA_SYNC_TO_DEVICE);
}
static int32_t s_sync_negative_offset(void) {
    return wp_sync(LIVE_BORROW, -1, 64, WASMOS_DMA_SYNC_TO_DEVICE);
}
static int32_t s_sync_zero_length(void) {
    return wp_sync(LIVE_BORROW, 0, 0, WASMOS_DMA_SYNC_TO_DEVICE);
}
static int32_t s_sync_bad_op(void) {
    return wp_sync(LIVE_BORROW, 0, 64, 9);
}
static int32_t s_sync_granted(void) {
    return wp_sync(LIVE_BORROW, 0, 64, WASMOS_DMA_SYNC_BIDIR);
}

/* -- unmap -------------------------------------------------------------- */

static int32_t s_unmap_no_capability(void) {
    use_context(CTX_BARE);
    return wp_unmap(LIVE_BORROW);
}
static int32_t s_unmap_no_capability_does_nothing(void) {
    use_context(CTX_BARE);
    (void)wp_unmap(LIVE_BORROW);
    return g_stub_unmap_calls;
}
static int32_t s_unmap_negative_borrow(void) {
    return wp_unmap(-1);
}
static int32_t s_unmap_granted(void) {
    return wp_unmap(LIVE_BORROW);
}

static const Scenario k_scenarios[] = {
    {"map(negative borrow)",
     WASMOS_ERR_DMA_INVALID,
     s_map_negative_borrow,
     "a widened negative handle must not be read as a large id"},
    {"map(negative offset)",
     WASMOS_ERR_DMA_INVALID,
     s_map_negative_offset,
     "the offset's sign is checked, not read as a large uint32 (the regression above)"},
    {"map(zero length)", WASMOS_ERR_DMA_INVALID, s_map_zero_length, nullptr},
    {"map(negative direction)",
     WASMOS_ERR_DMA_INVALID,
     s_map_negative_direction,
     "a negative direction is refused like a zero one (the regression above)"},
    {"map(zero direction)", WASMOS_ERR_DMA_INVALID, s_map_zero_direction, nullptr},
    {"map(no dma.buffer capability)",
     WASMOS_ERR_DMA_DENY,
     s_map_no_capability,
     "no mapping for a context holding no DMA capability (the regression above)"},
    {"map(no current process)", WASMOS_ERR_DMA_DENY, s_map_no_process, nullptr},
    {"map(direction not granted)",
     WASMOS_ERR_DMA_DENY,
     s_map_direction_not_granted,
     "FROM_DEVICE against a TO_DEVICE-only profile"},
    {"map(one of two directions granted)",
     WASMOS_ERR_DMA_DENY,
     s_map_direction_partly_granted,
     "every bit must be granted, not just one"},
    {"map(length over the budget)",
     WASMOS_ERR_DMA_RANGE,
     s_map_over_budget,
     "dma_max_bytes bounds a single mapping"},
    {"map(length at the budget)", 1, s_map_at_budget, "the boundary is inclusive"},
    {"map(device address outside every window)",
     WASMOS_ERR_DMA_RANGE,
     s_map_address_outside_window,
     "the address the device is programmed with must be in-window"},
    {"map(outside window undoes the mapping)",
     1,
     s_map_outside_window_undoes_mapping,
     "a refused call must not leave a live DMA window behind"},
    {"map(device address past i32)",
     WASMOS_ERR_DMA_ADDR_TOO_LARGE,
     s_map_address_over_i32,
     "an address the i32 return cannot carry is neither truncated nor reported as "
     "UNAVAILABLE, which means 'no slot or backing'"},
    {"map(granted)", 1, s_map_granted, "returns the device address"},
    {"map(granted keeps the mapping)", 0, s_map_granted_keeps_mapping, nullptr},
    {"map(stale borrow)", WASMOS_ERR_DMA_DENY, s_map_stale_borrow, nullptr},
    {"sync(no dma.buffer capability)",
     WASMOS_ERR_DMA_DENY,
     s_sync_no_capability,
     "sync is gated on dma.buffer like map (the regression above)"},
    {"sync(no capability touches nothing)", 0, s_sync_no_capability_does_nothing, nullptr},
    {"sync(negative borrow)", WASMOS_ERR_DMA_INVALID, s_sync_negative_borrow, nullptr},
    {"sync(negative offset)",
     WASMOS_ERR_DMA_INVALID,
     s_sync_negative_offset,
     "the range is validated, not only the borrow handle (the regression above)"},
    {"sync(zero length)", WASMOS_ERR_DMA_INVALID, s_sync_zero_length, nullptr},
    {"sync(unknown sync op)",
     WASMOS_ERR_DMA_INVALID,
     s_sync_bad_op,
     "an opcode outside WASMOS_DMA_SYNC_* is refused (the regression above)"},
    {"sync(granted)", WASMOS_ERR_NONE, s_sync_granted, nullptr},
    {"unmap(no dma.buffer capability)",
     WASMOS_ERR_DMA_DENY,
     s_unmap_no_capability,
     "unmap is gated on dma.buffer like map (the regression above)"},
    {"unmap(no capability touches nothing)", 0, s_unmap_no_capability_does_nothing, nullptr},
    {"unmap(negative borrow)", WASMOS_ERR_DMA_INVALID, s_unmap_negative_borrow, nullptr},
    {"unmap(granted)", WASMOS_ERR_NONE, s_unmap_granted, nullptr},
};

/* ------------------------------------------------------ dma_region_reserve */

/* The frame allocator behind dma_region_reserve. Strong definitions override
 * stubs_slab.c's weak ones: the next run handed out, and what came back.
 *
 * A granted region is written through phys_to_virt, so the runs it can be
 * granted from are host memory: RESERVE_ARENA_PAGES pages whose stand-in
 * physical address (virt_to_phys) phys_to_virt maps back onto them. The arena
 * is heap memory, so that address is computed at run time: folded against a
 * static array it becomes a relocation addend the linker truncates. A refused
 * run is never written and may be any address. */
#define RESERVE_ARENA_PAGES 2u
#define RESERVE_ARENA_BYTES (RESERVE_ARENA_PAGES * 4096u)
static uint8_t* g_reserve_arena;
static uint64_t g_arena_phys;
static uint64_t g_pfa_next;
static uint64_t g_pfa_last_ceiling;
static int g_pfa_alloc_calls;
static int g_pfa_free_calls;
static uint64_t g_pfa_freed_base;

extern "C" uint64_t pfa_alloc_pages_below(uint64_t pages, uint64_t max_addr) {
    (void)pages;
    g_pfa_alloc_calls++;
    g_pfa_last_ceiling = max_addr;
    return g_pfa_next;
}
extern "C" void pfa_free_pages(uint64_t base, uint64_t pages) {
    (void)pages;
    g_pfa_free_calls++;
    g_pfa_freed_base = base;
}

/* reset(), then narrows CTX_CAPABLE's DMA window to the arena, keeping its
 * one-page budget, so the arena is the one run a reservation is granted. */
static void reserve_reset(uint64_t next) {
    reset();
    wasmos_dma_window_t arena = {g_arena_phys, RESERVE_ARENA_BYTES};
    (void)capability_set_spawn_profile(CTX_CAPABLE,
                                       1u << CAP_DMA_BUFFER,
                                       0,
                                       nullptr,
                                       0,
                                       nullptr,
                                       WASMOS_DMA_DIR_BIDIR,
                                       CAPABLE_MAX_BYTES,
                                       1,
                                       &arena);
    g_pfa_next = next;
    g_pfa_last_ceiling = 0;
    g_pfa_alloc_calls = 0;
    g_pfa_free_calls = 0;
    g_pfa_freed_base = 0;
}

static void reserve_check(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  [FAIL] dma_region_reserve: %s\n", what);
    }
}

/* Every region allocator (WARP's region_alloc, the native driver API's
 * dma_region_alloc) takes its frames from dma_region_reserve, so the gate is
 * asserted once here: a refusal returns the frames it took, or never takes
 * any. */
static void run_reserve_cases(void) {
    uint64_t phys = 0;

    reserve_reset(g_arena_phys);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_NONE &&
                      phys == g_arena_phys && g_pfa_free_calls == 0,
                  "a page inside the window and the budget is granted and kept");
    reserve_check(g_pfa_last_ceiling == 0x80000000ull, "the frames are asked for below 2 GiB");

    reserve_reset(NARROW_WINDOW_BASE);
    phys = 0;
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_DMA_RANGE &&
                      g_pfa_free_calls == 1 && g_pfa_freed_base == NARROW_WINDOW_BASE && phys == 0,
                  "frames outside every approved window are refused and returned");

    reserve_reset(g_arena_phys);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 2, &phys) == WASMOS_ERR_DMA_RANGE &&
                      g_pfa_free_calls == 1,
                  "two pages against a one-page budget are refused and returned");

    /* Regression: 2026-11-25-dma-budget-check-then-charge -- the budget was
     * tested at reserve but charged only by the caller's commit after mapping,
     * so two reservations outstanding at once (two threads of one driver, on
     * two CPUs) both passed the test and together pinned twice the declared
     * budget. A reservation counts from the moment it is granted. */
    reserve_reset(g_arena_phys);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_NONE,
                  "the first page of a one-page budget is granted");
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_DMA_RANGE &&
                      g_pfa_free_calls == 1,
                  "a second page while the first is still being mapped is refused");

    /* Undoing a reservation whose mapping failed returns its frames and its
     * share of the budget, so the next reservation fits again. */
    reserve_reset(g_arena_phys);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_NONE,
                  "a page is granted before the mapping that fails");
    dma_region_unreserve(CTX_CAPABLE, phys, 1);
    reserve_check(g_pfa_free_calls == 1 && g_pfa_freed_base == phys,
                  "an undone reservation returns its frames");
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_NONE,
                  "an undone reservation returns its budget");

    reserve_reset(g_arena_phys);
    g_proc.context_id = CTX_BARE;
    reserve_check(dma_region_reserve(CTX_BARE, 1, &phys) == WASMOS_ERR_DMA_DENY &&
                      g_pfa_alloc_calls == 0,
                  "a context without dma.buffer is denied before any allocation");

    reserve_reset(g_arena_phys);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 0, &phys) == WASMOS_ERR_DMA_INVALID &&
                      dma_region_reserve(CTX_CAPABLE, DMA_REGION_MAX_PAGES + 1, &phys) ==
                          WASMOS_ERR_DMA_INVALID &&
                      g_pfa_alloc_calls == 0,
                  "zero pages and more than the cap are invalid");

    reserve_reset(0);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_DMA_UNAVAILABLE &&
                      g_pfa_free_calls == 0,
                  "an exhausted allocator is reported as unavailable");
}

/* Regression: #1318 -- dma_region_reserve handed its frames out as the
 * allocator left them. The native paths cleared them on their own; WARP's
 * region_alloc overlaid them into the guest as they were, so a WASM driver
 * read the poison pattern or firmware leftovers where a native one read
 * zeros. A granted region is zero-filled whoever asked for it. */
static void run_reserve_zero_cases(void) {
    uint64_t phys = 0;

    reserve_reset(g_arena_phys);
    memset(g_reserve_arena, 0xA5, RESERVE_ARENA_BYTES);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 1, &phys) == WASMOS_ERR_NONE &&
                      phys == g_arena_phys,
                  "a page of the arena is granted");
    bool zeroed = true;
    for (size_t i = 0; i < 4096u; ++i) {
        zeroed = zeroed && g_reserve_arena[i] == 0;
    }
    reserve_check(zeroed, "a granted region is zero-filled");
    reserve_check(g_reserve_arena[4096u] == 0xA5, "the page after the region is not written");

    /* A refused region is never written: its frames go back to the allocator
     * as they came. Two pages against the one-page budget lie inside the
     * window and are refused on the budget alone. */
    reserve_reset(g_arena_phys);
    memset(g_reserve_arena, 0xA5, RESERVE_ARENA_BYTES);
    reserve_check(dma_region_reserve(CTX_CAPABLE, 2, &phys) == WASMOS_ERR_DMA_RANGE &&
                      g_reserve_arena[0] == 0xA5,
                  "a region over the budget is refused untouched");
}

/* -------------------------------------------------------------------- main */

/* Runs every scenario after its own reset() and asserts its value against the
 * row's expectation, then the dma_region_reserve cases. Returns 0 when
 * g_failures is zero, 1 otherwise. */
int main(void) {
    g_reserve_arena = static_cast<uint8_t*>(aligned_alloc(4096u, RESERVE_ARENA_BYTES));
    if (!g_reserve_arena) {
        printf("test_hostcall_dma: no host memory for the reserve arena\n");
        return 1;
    }
    g_arena_phys = virt_to_phys(g_reserve_arena);
    reset();

    /* Randomized order: these scenarios share the capability table and the
     * stub's counters through reset(), so one leaving state behind must not be
     * able to make the next pass. Replay a failure with WASMOS_TEST_SEED. */
    const int scenario_count = (int)(sizeof(k_scenarios) / sizeof(k_scenarios[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, scenario_count);

    for (int i = 0; i < scenario_count; ++i) {
        const Scenario& sc = k_scenarios[order[i]];
        wasmos_test_case_begin(sc.what);
        reset();
        int32_t got = sc.run();
        wasmos_test_case_end();

        g_checks++;
        if (got != sc.expect) {
            g_failures++;
            printf("  [FAIL] %s: expected %d, got %d\n", sc.what, sc.expect, got);
        }
    }

    run_reserve_cases();
    run_reserve_zero_cases();

    printf("test_hostcall_dma: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
