/* Host unit test for WFS reads into a client's transfer buffer (wfs_read.h,
 * wfs_read_init_sink; wfs_block.h, direct reads).
 *
 * Regression: 2026-12-02-wfs-read-block-at-a-time -- a READ moved one 4 KiB
 * filesystem block per block-server round trip, and re-resolved the object
 * record before each, so a 64 KiB read cost 32 sequential requests. Doom's
 * start-up read a 28 MB WAD at about 3 MB/s under HVF (22 ms per 64 KiB
 * refill), nine seconds of a ten-second start. A run of whole blocks now lands
 * in the client's buffer in one request, written there by the block server.
 *
 * The fake server (stubs_wfs_block_server.c) serves BLOCK_DST_XFER_BUFFER only
 * through a live reborrow made to itself, so a request naming a stale grant --
 * the one a restart leaves behind -- fails here as it would on a device.
 */
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "stubs_wfs_block_server.h"
#include "wasmos_status.h"
#include "wfs_format.h"
#include "wfs_mount.h"
#include "wfs_read.h"
#include "wfs_super.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

static void expect_u32(uint32_t got, uint32_t want, const char* what) {
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("[fail] %s: got %u, want %u\n", what, (unsigned)got, (unsigned)want);
    }
}

static const uint8_t k_uuid[WFS_UUID_LEN] = {
    0x51, 0x02, 0x7d, 0x13, 0xa4, 0x60, 0x4e, 0x2b, 0x9f, 0x31, 0x08, 0xc6, 0x7a, 0x55, 0xe0, 0x19};
#define TEST_NOW_NS 1750000000000000000ull
#define VOL_16M (16ull * 1024ull * 1024ull)
#define BLOCK 4096u
/* Not a whole number of blocks, so the last block is partial. */
#define FILE_SIZE (200u * 1024u + 123u)

static wfs_mkfs_layout_t g_layout;
static wfs_volume_t g_vol;
static uint32_t g_file_id;

static uint8_t pattern(uint64_t at) {
    return (uint8_t)(7u + (uint32_t)(at & 0xFFu) * 3u + (uint32_t)((at >> 8) & 0xFFu));
}

static int read_file(void* c, uint64_t off, void* dst, uint32_t len) {
    uint32_t i;
    (void)c;
    for (i = 0; i < len; ++i) {
        ((uint8_t*)dst)[i] = pattern(off + i);
    }
    return 0;
}

static int setup(void) {
    static wfs_mkfs_entry_t entries[1];
    static wfs_mkfs_node_t plan[1];
    wfs_mkfs_params_t params;
    wfs_mkfs_sink_t sink;
    wfs_mount_ctx_t m;
    wasmos_wasm_coroutine_t task;

    if (wfs_stub_build_volume(VOL_16M, BLOCK, k_uuid, TEST_NOW_NS, &g_layout) != 0) {
        expect(0, "build a volume");
        return -1;
    }
    memset(entries, 0, sizeof(entries));
    memset(plan, 0, sizeof(plan));
    entries[0].name = "wad";
    entries[0].name_len = 3u;
    entries[0].parent = WFS_MKFS_ROOT;
    entries[0].mode = 0644u;
    entries[0].size = FILE_SIZE;
    entries[0].read = read_file;
    memset(&params, 0, sizeof(params));
    params.size_bytes = VOL_16M;
    params.block_size = BLOCK;
    params.now_ns = TEST_NOW_NS;
    memcpy(params.uuid, k_uuid, WFS_UUID_LEN);
    sink.ctx = 0;
    sink.write_block = wfs_stub_sink_write;
    if (wfs_mkfs_format_tree(&params, entries, 1u, plan, &sink, &g_layout) != WASMOS_ERR_NONE) {
        expect(0, "format a volume with one file");
        return -1;
    }
    g_file_id = plan[0].object_id;
    memset(&m, 0, sizeof(m));
    memset(&g_vol, 0, sizeof(g_vol));
    m.vol = &g_vol;
    if (wfs_stub_run_task(&task, wfs_mount_task, &m) != 0) {
        expect(0, "mount the volume");
        return -1;
    }
    memset(wfs_stub_client_buf, 0xEE, sizeof(wfs_stub_client_buf));
    return 0;
}

/* Read [offset, offset + len) of the file into the client buffer at
 * `dst_offset`, the way fs_wfs serves a READ: the object record resolved once,
 * the client's grant armed for the request when `arm` is set and dropped at its
 * end. Counters are reset after the record is loaded, so they count the read
 * alone. */
static int32_t read_sink(uint64_t offset, uint32_t len, uint32_t dst_offset, int arm,
                         uint32_t* out_done) {
    wfs_object_ctx_t o;
    wfs_read_ctx_t r;
    wasmos_wasm_coroutine_t task;
    wfs_block_t* b = wfs_stub_block();
    int32_t rc;
    /* The server's behaviour is the case's setting, not a counter, and a
     * restart is meant for the READ: it is held back while the record is
     * resolved, which would otherwise consume it, and restored after the reset
     * that would clear it. */
    uint32_t limit = wfs_stub_direct_limit;
    int refuse = wfs_stub_direct_refuse;
    int die_next = wfs_stub_die_next;
    int replace = wfs_stub_replace;

    wfs_stub_die_next = 0;
    wfs_stub_replace = 0;

    memset(&o, 0, sizeof(o));
    o.vol = &g_vol;
    o.object_id = g_file_id;
    if (wfs_stub_run_task(&task, wfs_object_task, &o) != 0) {
        return -1;
    }
    wfs_stub_reset_counters();
    wfs_stub_direct_limit = limit;
    wfs_stub_direct_refuse = refuse;
    if (arm) {
        expect(wfs_block_direct_arm(b, WFS_STUB_UPSTREAM_BORROW) == 1, "the client buffer arms");
    }
    wfs_stub_die_next = die_next;
    wfs_stub_replace = replace;
    memset(&r, 0, sizeof(r));
    wfs_read_init_sink(
        &r, &g_vol, &o.out, o.inline_data, offset, WFS_STUB_CLIENT_BUF_ID, dst_offset, len);
    rc = wfs_stub_run_task(&task, wfs_read_task, &r);
    if (out_done) {
        *out_done = r.done;
    }
    return rc;
}

static uint32_t mismatches(uint64_t offset, uint32_t len, uint32_t dst_offset) {
    uint32_t bad = 0u;
    uint32_t i;
    for (i = 0; i < len; ++i) {
        if (wfs_stub_client_buf[dst_offset + i] != pattern(offset + i)) {
            bad++;
        }
    }
    return bad;
}

/* 64 KiB of whole blocks is one request, landed by the server. */
static void test_a_block_aligned_read_is_one_request(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    expect(read_sink(0u, 64u * 1024u, 0u, 1, &done) == 0, "the read completes");
    expect_u32(done, 64u * 1024u, "every byte is delivered");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect_u32(wfs_stub_req_count, 1u, "one block request for sixteen blocks");
    expect_u32(wfs_stub_direct_reads, 1u, "and the server wrote the client buffer itself");
    wfs_block_direct_disarm(wfs_stub_block());
    expect_u32(wfs_stub_reborrows_live, 0u, "the reborrow ends with the request");
    wfs_stub_teardown();
}

/* A partial first and last block are staged; the whole blocks between are one
 * run. The bytes land at the destination offset, past the end of the file
 * included. */
static void test_an_unaligned_read_stages_only_its_partial_blocks(void) {
    uint32_t done = 0u;
    const uint64_t offset = 1000u;
    const uint32_t len = FILE_SIZE; /* runs past the end */
    const uint32_t want = FILE_SIZE - 1000u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    expect(read_sink(offset, len, 256u, 1, &done) == 0, "the read completes");
    expect_u32(done, want, "a read past the end is short, not failed");
    expect_u32(mismatches(offset, done, 256u), 0u, "the bytes are the file's, at the offset");
    expect(wfs_stub_direct_reads >= 1u, "the whole blocks went directly");
    /* Head block, the runs of whole blocks (64 KiB each at most), tail block. */
    expect(wfs_stub_req_count <= 6u, "a few requests, not one per block");
    wfs_block_direct_disarm(wfs_stub_block());
    wfs_stub_teardown();
}

/* A server that moves fewer sectors than asked reports the short count, and
 * the read continues from there rather than skipping or repeating. */
static void test_a_short_transfer_continues_where_it_stopped(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    wfs_stub_direct_limit = 16u; /* two blocks per request */
    expect(read_sink(0u, 64u * 1024u, 0u, 1, &done) == 0, "the read completes");
    expect_u32(done, 64u * 1024u, "every byte is delivered");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect_u32(wfs_stub_direct_reads, 8u, "eight two-block transfers");
    wfs_block_direct_disarm(wfs_stub_block());
    wfs_stub_teardown();
}

/* A server that dies holding a direct read is succeeded; the read is resent
 * naming a reborrow to the successor, since the dead one's grant went with it. */
static void test_a_restart_relends_the_client_buffer(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    const int32_t first_server = wfs_stub_live_endpoint;

    wfs_stub_die_next = 1;
    wfs_stub_replace = 1;
    expect(read_sink(0u, 64u * 1024u, 0u, 1, &done) == 0, "the read survives the restart");
    expect(wfs_stub_die_next == 0 && wfs_stub_live_endpoint != first_server,
           "the server died holding the direct read and was succeeded");
    expect_u32(done, 64u * 1024u, "every byte is delivered");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect(wfs_stub_last_reborrow_endpoint == wfs_stub_live_endpoint,
           "the buffer is lent to the successor");
    expect_u32(wfs_stub_reborrows_live, 1u, "and only to it");
    wfs_block_direct_disarm(wfs_stub_block());
    expect_u32(wfs_stub_reborrows_live, 0u, "the reborrow ends with the request");
    wfs_stub_teardown();
}

/* With nothing to re-lend -- a client talking to the backend directly -- the
 * sink is still served, block by block through the staged buffer. */
static void test_without_a_grant_the_read_stages(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    expect(wfs_block_direct_arm(wfs_stub_block(), 0) == 0, "there is nothing to arm");
    expect(read_sink(0u, 3u * BLOCK, 0u, 0, &done) == 0, "the read completes");
    expect_u32(done, 3u * BLOCK, "every byte is delivered");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect_u32(wfs_stub_direct_reads, 0u, "nothing went directly");
    wfs_stub_teardown();
}

/* A server that refuses a direct read -- one that may not map the buffer for
 * DMA, say -- refuses the destination, not the read: the blocks are read again
 * through the staged path and the client gets its bytes.
 *
 * Regression: 2026-12-02-wfs-direct-refusal-fails-read -- virtio-blk refused
 * a 64 KiB mapping past its declared DMA budget, and the refusal failed the
 * READ, so Doom found no header in its WAD. */
static void test_a_refused_direct_read_falls_back_to_staging(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    wfs_stub_direct_refuse = 1;
    expect(read_sink(0u, 64u * 1024u, 0u, 1, &done) == 0, "the read completes");
    expect_u32(done, 64u * 1024u, "every byte is delivered");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect_u32(wfs_stub_direct_reads, 1u, "the server was asked once, not per block");
    wfs_block_direct_disarm(wfs_stub_block());
    expect_u32(wfs_stub_reborrows_live, 0u, "no reborrow outlives the request");
    wfs_stub_teardown();
}

static uint32_t identity_redirect(void* user, uint32_t block) {
    (void)user;
    return block;
}

/* A read redirect maps blocks a transaction holds in the log; only the staged
 * path applies it, so a redirected read never goes directly. */
static void test_a_redirected_read_never_goes_directly(void) {
    uint32_t done = 0u;

    if (setup() != 0) {
        wfs_stub_teardown();
        return;
    }
    wfs_block_set_redirect(wfs_stub_block(), identity_redirect, 0);
    expect(read_sink(0u, 2u * BLOCK, 0u, 1, &done) == 0, "the read completes");
    expect_u32(mismatches(0u, done, 0u), 0u, "the bytes are the file's");
    expect_u32(wfs_stub_direct_reads, 0u, "nothing went directly");
    wfs_block_set_redirect(wfs_stub_block(), 0, 0);
    wfs_block_direct_disarm(wfs_stub_block());
    wfs_stub_teardown();
}

static const wasmos_test_void_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_a_block_aligned_read_is_one_request),
    WASMOS_TEST_CASE(test_an_unaligned_read_stages_only_its_partial_blocks),
    WASMOS_TEST_CASE(test_a_short_transfer_continues_where_it_stopped),
    WASMOS_TEST_CASE(test_a_restart_relends_the_client_buffer),
    WASMOS_TEST_CASE(test_without_a_grant_the_read_stages),
    WASMOS_TEST_CASE(test_a_redirected_read_never_goes_directly),
    WASMOS_TEST_CASE(test_a_refused_direct_read_falls_back_to_staging),
};

int main(void) {
    uint64_t seed = wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));

    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_wfs_read_direct: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_wfs_read_direct: %d checks passed\n", g_checks);
    return 0;
}
