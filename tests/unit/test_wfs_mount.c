/* Host unit test for the WFS driver operations: mount, group descriptors and
 * object records, run as tasks on the SYSTEM coroutine runtime against a volume
 * mkfs_wfs built.
 *
 * Nothing here reimplements scheduling. The suite links the real
 * coroutines_wasm.c, coroutines_core.c and ipc_future_wasm.c and drives them through
 * wfs_stub_run_task, so what is exercised is the runtime's own parking and
 * resumption. The device below the driver is the shared fake BLOCK server in
 * stubs_wfs_block_server.c, which also puts the request encoding under test.
 */
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "stubs_wfs_block_server.h"
#include "wasmos_status.h"
#include "wfs_block.h"
#include "wfs_crc32c.h"
#include "wfs_format.h"
#include "wfs_mount.h"
#include "wfs_ops.h"
#include "wfs_super.h"
#include "wfs_sync.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

static void expect_rc(wasmos_error_code_t got, wasmos_error_code_t want, const char* what) {
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("[fail] %s: got %s (%d), want %s (%d)\n",
               what,
               wasmos_strerror(got),
               (int)got,
               wasmos_strerror(want),
               (int)want);
    }
}

static void expect_u32_eq(uint32_t got, uint32_t want, const char* what) {
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("[fail] %s: got %u, want %u\n", what, (unsigned)got, (unsigned)want);
    }
}

static const uint8_t k_uuid[WFS_UUID_LEN] = {
    0x30, 0x91, 0x4c, 0x02, 0xbb, 0x77, 0x41, 0x18, 0x8e, 0x5a, 0x22, 0xd9, 0x6f, 0x40, 0x13, 0xc7};
#define TEST_NOW_NS 1750000000000000000ull
#define VOL_16M (16ull * 1024ull * 1024ull)

/* Reseal a superblock image in place for `location`, so a case can edit a
 * checksummed field and still exercise the path it means to rather than the
 * checksum path. */
static void reseal_super(uint8_t* sb, uint64_t location) {
    uint8_t* csum = sb + offsetof(struct wfs_superblock, checksum);
    uint32_t c;

    csum[0] = 0;
    csum[1] = 0;
    csum[2] = 0;
    csum[3] = 0;
    c = wfs_checksum_struct(
        k_uuid, location, sb, WFS_SUPER_SIZE, (uint32_t)offsetof(struct wfs_superblock, checksum));
    csum[0] = (uint8_t)(c & 0xFFu);
    csum[1] = (uint8_t)((c >> 8) & 0xFFu);
    csum[2] = (uint8_t)((c >> 16) & 0xFFu);
    csum[3] = (uint8_t)((c >> 24) & 0xFFu);
}

static wfs_mkfs_layout_t g_layout;

static int build_volume(uint64_t size, uint32_t block_size) {
    return wfs_stub_build_volume(size, block_size, k_uuid, TEST_NOW_NS, &g_layout);
}

static int32_t run_mount(wfs_mount_ctx_t* ctx, wfs_volume_t* vol) {
    wasmos_wasm_coroutine_t task;

    memset(ctx, 0, sizeof(*ctx));
    memset(vol, 0, sizeof(*vol));
    ctx->vol = vol;
    return wfs_stub_run_task(&task, wfs_mount_task, ctx);
}

static int32_t run_object(wfs_object_ctx_t* ctx, const wfs_volume_t* vol, uint32_t object_id) {
    wasmos_wasm_coroutine_t task;

    memset(ctx, 0, sizeof(*ctx));
    ctx->vol = vol;
    ctx->object_id = object_id;
    return wfs_stub_run_task(&task, wfs_object_task, ctx);
}

static int32_t run_group(wfs_group_ctx_t* ctx, const wfs_volume_t* vol, uint32_t group) {
    wasmos_wasm_coroutine_t task;

    memset(ctx, 0, sizeof(*ctx));
    ctx->vol = vol;
    ctx->group = group;
    return wfs_stub_run_task(&task, wfs_group_task, ctx);
}

/* ---- mount --------------------------------------------------------------- */

static void test_mount_reads_a_volume_mkfs_wrote(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "the mount task completes");
    expect(vol.mounted == 1u, "the volume is mounted");
    expect(wfs_stub_reads > 0u, "it read from the device");

    expect(vol.super.block_size == 4096u, "block size");
    expect(vol.super.total_blocks == g_layout.total_blocks, "block count");
    expect(vol.super.group_count == g_layout.group_count, "group count");
    expect(vol.super.root_object_id == WFS_OBJECT_ROOT, "root object id");
    expect(vol.super.needs_replay == 0u, "a fresh volume needs no replay");
    expect(vol.super.read_only == 0u, "and mounts writable");
    expect(memcmp(vol.super.uuid, k_uuid, WFS_UUID_LEN) == 0, "uuid");

    wfs_stub_teardown();
}

/* Regression: 2026-08-24-wfs-yield-local — the block number a step was about to
 * read was held in a C LOCAL. The runtime preserves no stack across a resume, so
 * on the resume path that local was read uninitialised and the request went out
 * for whatever the stack held. The visible cost is a read of the wrong block, so
 * this pins the SEQUENCE of blocks mount asks for rather than only the count. It
 * also covers the request encoding: the fake server divides the lba back out by
 * the sector count, so a wrong scaling shows up here too.
 */
static void test_mount_requests_exactly_the_blocks_it_should(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(g_layout.group_count == 1u, "a 16 MiB volume is one group");
    expect(run_mount(&ctx, &vol) == 0, "mount");

    /* Block 0 for the superblock, the one descriptor-table block, and the
     * journal superblock -- whose geometry and tail a transaction cannot be
     * opened without (§14). Mount reads neither the object table, nor the
     * bitmaps, nor the log itself: this volume is clean, so §15 skips the
     * replay scan. */
    expect(wfs_stub_req_count == 3u, "mount reads exactly three blocks");
    if (wfs_stub_req_count >= 3u) {
        expect(wfs_stub_req_blocks[0] == 0u, "the first read is block 0, for the superblock");
        expect(wfs_stub_req_blocks[1] == g_layout.group_table_start,
               "the second read is the group descriptor table");
        expect(wfs_stub_req_blocks[2] == g_layout.journal_start,
               "the third read is the journal superblock");
    }
    expect(wfs_stub_last_sectors == 4096u / WFS_SECTOR_BYTES,
           "a filesystem block is requested as its whole run of sectors");

    wfs_stub_teardown();
}

/* The staged block is a one-block cache, so a read of the block already staged
 * must not reach the device. */
static void test_the_staged_block_is_a_cache(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_object_ctx_t o;
    uint32_t after_first;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");

    expect(run_object(&o, &vol, WFS_OBJECT_ROOT) == 0, "read the root object");
    after_first = wfs_stub_reads;
    expect(run_object(&o, &vol, WFS_OBJECT_ROOT) == 0, "read it again");
    expect(wfs_stub_reads == after_first, "a second read of a staged block costs no request");

    wfs_stub_teardown();
}

/* ---- object records ------------------------------------------------------ */

static void test_the_root_object_reads_back_as_mkfs_wrote_it(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_object_ctx_t o;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");
    expect(run_object(&o, &vol, WFS_OBJECT_ROOT) == 0, "the root record reads and verifies");

    expect(o.out.object_id == WFS_OBJECT_ROOT, "object id");
    expect(o.out.type == WFS_TYPE_DIR, "the root is a directory");
    expect(o.out.link_count == 2u, "link count is 2");
    expect(o.out.size == 4096u, "size is one directory block");
    expect(o.out.extent_count == 1u, "one extent");
    expect(o.out.extents[0].physical_block == g_layout.root_data_block,
           "the extent points at the root's data block");
    expect(o.out.extents[0].length == 1u, "the extent is one block");
    expect(o.out.extent_tree_block == 0u, "an inline extent needs no tree");
    expect(o.out.mtime == TEST_NOW_NS, "timestamps round-trip");

    wfs_stub_teardown();
}

static void test_an_unallocated_object_is_refused(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_object_ctx_t o;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");

    /* A task that fails rejects its completion future, so the join reports the
     * packed code directly — no separate status channel. */
    expect_rc((wasmos_error_code_t)run_object(&o, &vol, WFS_OBJECT_INVALID),
              WASMOS_ERR_FS_NOT_FOUND,
              "object 0 is refused");
    expect_rc((wasmos_error_code_t)run_object(&o, &vol, vol.super.total_objects),
              WASMOS_ERR_FS_NOT_FOUND,
              "an id past the table is refused");
    /* An id inside the table but never allocated has a zeroed record, whose
     * checksum cannot match: corrupt, not merely absent. Telling the two apart
     * is the bitmap's job, not the record reader's. */
    expect_rc((wasmos_error_code_t)run_object(&o, &vol, WFS_OBJECT_FIRST),
              WASMOS_ERR_FS_CHECKSUM,
              "an unallocated record does not verify");

    wfs_stub_teardown();
}

/* A record is checksummed under its object id, so one moved to another slot must
 * not verify there (§13). */
static void test_an_object_record_is_bound_to_its_slot(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_object_ctx_t o;
    uint8_t* table;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    table = wfs_stub_image + (size_t)g_layout.object_table_start * g_layout.block_size;
    memcpy(table + (size_t)2u * WFS_OBJECT_SIZE, table + WFS_OBJECT_SIZE, WFS_OBJECT_SIZE);

    expect(run_mount(&ctx, &vol) == 0, "mount");
    expect_rc((wasmos_error_code_t)run_object(&o, &vol, 2u),
              WASMOS_ERR_FS_CHECKSUM,
              "a transplanted record is refused");

    wfs_stub_teardown();
}

/* ---- group descriptors --------------------------------------------------- */

static void test_group_descriptors_read_back(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_group_ctx_t g;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");

    expect(run_group(&g, &vol, 0u) == 0, "group 0's descriptor verifies");
    expect(g.out.block_bitmap == g_layout.bitmap_start, "it names its block bitmap");
    expect(g.out.object_bitmap == g_layout.bitmap_start + 1u, "it names its object bitmap");
    expect(g.out.object_table == g_layout.object_table_start, "it names its object table slice");
    expect(g.out.free_blocks == g_layout.free_blocks, "one group's free count is the volume's");

    expect_rc((wasmos_error_code_t)run_group(&g, &vol, vol.super.group_count),
              WASMOS_ERR_FS_CORRUPT,
              "a group past the table is refused");

    wfs_stub_teardown();
}

/* Mount verifies every descriptor before declaring the volume usable, and the
 * child task's failure reaches it through the join. */
static void test_mount_refuses_a_volume_with_a_bad_descriptor(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    uint8_t* table;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    table = wfs_stub_image + (size_t)g_layout.group_table_start * g_layout.block_size;
    table[4] = (uint8_t)(table[4] ^ 0x10u);

    expect_rc((wasmos_error_code_t)run_mount(&ctx, &vol),
              WASMOS_ERR_FS_CHECKSUM,
              "a corrupted group descriptor fails the mount");
    expect(vol.mounted == 0u, "and the volume is not marked mounted");

    wfs_stub_teardown();
}

/* ---- mount failure paths ------------------------------------------------- */

static void test_mount_refuses_a_device_that_holds_no_volume(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    memset(wfs_stub_image, 0, g_layout.block_size);

    expect_rc((wasmos_error_code_t)run_mount(&ctx, &vol),
              WASMOS_ERR_FS_BAD_MAGIC,
              "an unformatted device");
    expect(vol.mounted == 0u, "nothing is mounted");

    wfs_stub_teardown();
}

/* A device error must reach the awaiting task. The future bridge rejects on
 * BLOCK_IPC_ERROR, so the failure arrives at the await rather than being
 * swallowed into a silent retry. */
static void test_a_device_error_fails_the_mount(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    wfs_stub_fail_next = 1;

    expect_rc((wasmos_error_code_t)run_mount(&ctx, &vol),
              WASMOS_ERR_FS_IO,
              "a failed transfer fails the mount");
    /* And it must not leave the device's leftover bytes looking cached. */
    expect(wfs_stub_block()->staged_block == WFS_BLOCK_NONE, "the cache tag is cleared on failure");
    expect(vol.mounted == 0u, "nothing is mounted");

    wfs_stub_teardown();
}

/* A send that cannot be issued must fail the same way: the bridge returns an
 * already-rejected future rather than NULL, so the await path is identical. */
static void test_a_failed_send_fails_the_mount(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    wfs_stub_send_status = -1;

    expect(run_mount(&ctx, &vol) != 0, "an unsendable request fails the mount");
    expect(vol.mounted == 0u, "nothing is mounted");
    wfs_stub_send_status = 0;

    wfs_stub_teardown();
}

/* A volume that was not unmounted cleanly has its log REPLAYED before it is
 * handed out (§15, §21), and comes back WRITABLE.
 *
 * That is the whole point of the journal: every metadata write goes through a
 * transaction, so a crash left either a transaction the replay applies or one it
 * discards whole, and there is no third state a mount would have to refuse to
 * write over. The volume goes on saying DIRTY until a clean unmount clears it,
 * which costs each mount a replay of an empty log and nothing else. */
static void test_a_dirty_volume_replays_and_stays_writable(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    uint8_t* sb;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    sb = wfs_stub_image + WFS_SUPER_OFFSET;
    sb[offsetof(struct wfs_superblock, state)] = (uint8_t)WFS_STATE_DIRTY;
    /* The state is inside the checksummed image, so without resealing the case
     * would exercise the checksum path instead of the dirty-mount one. */
    reseal_super(sb, 0u);

    expect(run_mount(&ctx, &vol) == 0, "a dirty volume still mounts");
    expect(ctx.replayed == 0u, "its log held nothing to replay");
    expect(vol.super.needs_replay == 0u, "so the replay it asked for is discharged");
    expect(vol.super.read_only == 0u, "and it is writable");

    wfs_stub_teardown();
}

/* Every permitted block size must mount: the block layer adopts the volume's
 * size after reading block 0 at the default. */
static void test_every_block_size_mounts(void) {
    static const uint32_t sizes[3] = {4096u, 8192u, 16384u};
    uint32_t i;

    for (i = 0; i < 3u; ++i) {
        wfs_mount_ctx_t ctx;
        wfs_volume_t vol;

        if (build_volume(64ull * 1024ull * 1024ull, sizes[i]) != 0) {
            expect(0, "build a volume");
            continue;
        }
        expect(run_mount(&ctx, &vol) == 0, "mount at a permitted block size");
        expect(vol.super.block_size == sizes[i], "the volume's size was adopted");
        expect(wfs_stub_block()->block_size == sizes[i], "and whole blocks are transferred");
        expect(wfs_stub_last_sectors == sizes[i] / WFS_SECTOR_BYTES,
               "the request names the block's whole run of sectors");
        wfs_stub_teardown();
    }
}

/* ---- runner -------------------------------------------------------------- */

/* ---- backup superblocks -------------------------------------------------- */

/* A volume with at least two groups, so group 1 carries a backup (§5). At the
 * smallest block size a group spans 128 MiB, which is why this fixture is large;
 * the two larger block sizes put group 1 at 512 MiB and 2 GiB, out of reach of a
 * RAM-backed test, so the scan's block-size enumeration is covered by
 * wfs_super_backup_offset in test_wfs_format.c rather than here. */
#define VOL_132M (132ull * 1024ull * 1024ull)

/* Destroy the primary superblock's identity, leaving the backups intact. */
static void wreck_primary(void) {
    memset(wfs_stub_image + WFS_SUPER_OFFSET, 0, WFS_SUPER_SIZE);
}

/* Regression: 2026-08-24-wfs-backup-superblock
 *
 * §5 makes the backup scan part of the mount procedure -- read the primary, and
 * if it does not validate, scan for backups and take the valid copy with the
 * highest generation. Mount used to stop at the first step, so a volume whose
 * primary was damaged failed to mount even though mkfs had written an intact
 * copy at the first block of group 1. */
static void test_a_damaged_primary_mounts_from_a_backup(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    uint32_t expect_blocks;
    uint32_t expect_groups;

    if (build_volume(VOL_132M, 4096u) != 0) {
        expect(0, "build a volume with two groups");
        return;
    }
    expect(g_layout.group_count >= 2u, "the fixture spans enough groups to carry a backup");
    expect_blocks = g_layout.total_blocks;
    expect_groups = g_layout.group_count;

    wreck_primary();

    expect(run_mount(&ctx, &vol) == 0, "the mount completes from a backup");
    expect(vol.mounted == 1u, "the volume is mounted");
    expect(vol.super.block_size == 4096u, "the backup reports the block size");
    expect(vol.super.total_blocks == expect_blocks, "and the block count");
    expect(vol.super.group_count == expect_groups, "and the group count");
    expect(vol.super.root_object_id == WFS_OBJECT_ROOT, "and the root object id");
    expect(memcmp(vol.super.uuid, k_uuid, WFS_UUID_LEN) == 0, "and the volume uuid");
    /* Recovered, not repaired: the primary is still damaged and this copy's
     * generation may trail it, so the volume serves reads until fsck rebuilds
     * the primary. */
    expect(vol.super.read_only == 1u, "a volume mounted from a backup is read-only");

    wfs_stub_teardown();
}

/* The scan reads `generation` and adopts what it finds, rather than treating any
 * valid copy as equivalent to the primary's. */
static void test_the_backup_generation_is_adopted(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    uint8_t* backup;
    uint32_t i;

    if (build_volume(VOL_132M, 4096u) != 0) {
        expect(0, "build a volume with two groups");
        return;
    }
    backup = wfs_stub_image + (size_t)wfs_super_backup_offset(4096u, 1u);
    /* A backup is sealed under its own block number (§13), not under 0. */
    for (i = 0; i < 4u; ++i) {
        backup[offsetof(struct wfs_superblock, generation) + i] = (i == 0) ? 9u : 0u;
    }
    reseal_super(backup, WFS_BLOCKS_PER_GROUP(4096u));

    wreck_primary();

    expect(run_mount(&ctx, &vol) == 0, "the mount completes from the backup");
    expect(vol.super.generation == 9u, "the generation comes from the copy that was used");

    wfs_stub_teardown();
}

/* A single-group volume carries no backup at all (§5), so there is nothing to
 * fall back to and the mount must report why the PRIMARY failed. Reporting a
 * scan-shaped error instead would send a reader looking for a backup that this
 * geometry never had. */
static void test_a_volume_with_no_backup_reports_the_primary_failure(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(g_layout.group_count == 1u, "the fixture is a single group, so it carries no backup");

    wreck_primary();

    expect_rc((wasmos_error_code_t)run_mount(&ctx, &vol),
              WASMOS_ERR_FS_BAD_MAGIC,
              "the mount fails with the primary's own reason");
    expect(vol.mounted == 0u, "and nothing is mounted");

    wfs_stub_teardown();
}

/* A backup that does not validate is not usable either: the scan must reject it
 * and leave the mount reporting the primary's failure, not adopt a copy whose
 * checksum it could not confirm. */
static void test_a_damaged_backup_is_not_adopted(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    uint8_t* backup;

    if (build_volume(VOL_132M, 4096u) != 0) {
        expect(0, "build a volume with two groups");
        return;
    }
    backup = wfs_stub_image + (size_t)wfs_super_backup_offset(4096u, 1u);
    /* Keep the magic so the copy is FOUND, and break a checksummed field so it
     * fails verification -- the case is about rejecting an invalid copy, not
     * about failing to find one. */
    backup[offsetof(struct wfs_superblock, root_object_id)] ^= 0xFFu;

    wreck_primary();

    expect_rc((wasmos_error_code_t)run_mount(&ctx, &vol),
              WASMOS_ERR_FS_BAD_MAGIC,
              "an unverifiable backup leaves the primary's failure standing");
    expect(vol.mounted == 0u, "and nothing is mounted");

    wfs_stub_teardown();
}

/* Highest generation wins, which is what makes "choose the valid copy" decidable
 * when several validate. Tested directly: a second backup sits at group 3, which
 * at the smallest block size is 384 MiB into the volume -- past what a RAM-backed
 * fixture can hold, so the rule is exercised as a rule. */
static void test_the_highest_generation_is_preferred(void) {
    wfs_super_t a;
    wfs_super_t b;

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));

    a.generation = 4u;
    b.generation = 7u;
    expect(wfs_super_backup_prefer(&a, 0, &b) != 0, "the first valid copy is taken");
    expect(wfs_super_backup_prefer(&a, 1, &b) != 0, "a newer copy replaces an older one");
    expect(wfs_super_backup_prefer(&b, 1, &a) == 0, "an older copy does not replace a newer one");

    b.generation = 4u;
    expect(wfs_super_backup_prefer(&a, 1, &b) == 0,
           "an equal generation keeps the copy already held, so the scan order decides");
}

/* Regression: 2026-08-26-wfs-block-write-unstaged
 *
 * A write request names the client's staging buffer, so the staged block has
 * to be copied into that buffer before the request goes out — the reverse of what
 * wfs_block_take does for a read. wfs_block_write_begin submitted the request
 * without staging anything, so a write persisted whatever the shared buffer
 * happened to hold. Nothing had exercised the write path yet, which is why it
 * went unnoticed; the allocator is its first caller.
 *
 * Driven through a task because the block layer is only reachable that way: a
 * write is a future to await like any other. */
typedef enum {
    RT_PC_START = 0,
    RT_PC_WRITTEN,
    RT_PC_REREAD,
} rt_pc_t;

typedef struct {
    rt_pc_t pc;
    uint32_t block;
    uint8_t pattern;
    wasmos_error_code_t err;
} rt_ctx_t;

static int32_t roundtrip_task(void* user, uintptr_t* out_value) {
    rt_ctx_t* ctx = (rt_ctx_t*)user;
    wfs_block_t* b = wfs_stub_block();
    uint32_t i;

    (void)out_value;

    switch (ctx->pc) {
    case RT_PC_START:
        /* Fill the staged block with a position-dependent pattern, so a write
         * that lands truncated or shifted fails rather than matching. */
        for (i = 0; i < wfs_stub_block_size; ++i) {
            wfs_block_data(b)[i] = (uint8_t)(ctx->pattern + (uint8_t)(i & 0xFFu));
        }
        WFS_AWAIT(ctx, wfs_block_write_begin(b, ctx->block), RT_PC_WRITTEN);
        /* fall through */

    case RT_PC_WRITTEN:
        ctx->err = wfs_block_take(b);
        if (ctx->err != WASMOS_ERR_NONE) {
            return (int32_t)ctx->err;
        }
        /* Drop the staged copy: without this the re-read is a cache hit and the
         * case would compare the block against itself in memory. */
        wfs_block_invalidate(b);
        WFS_AWAIT(ctx, wfs_block_read_begin(b, ctx->block), RT_PC_REREAD);
        /* fall through */

    case RT_PC_REREAD:
        ctx->err = wfs_block_take(b);
        return (int32_t)ctx->err;

    default:
        return (int32_t)WASMOS_ERR_FS_CORRUPT;
    }
}

static void test_a_written_block_reads_back(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wasmos_wasm_coroutine_t task;
    rt_ctx_t rt;
    uint32_t mismatches = 0u;
    uint32_t i;
    uint32_t target;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");

    /* A block past every metadata region, so the case cannot corrupt the volume
     * it is running on. */
    target = vol.super.total_blocks - 1u;

    memset(&rt, 0, sizeof(rt));
    rt.block = target;
    rt.pattern = 0x40u;
    expect(wfs_stub_run_task(&task, roundtrip_task, &rt) == 0, "the write and re-read complete");

    for (i = 0; i < wfs_stub_block_size; ++i) {
        if (wfs_block_data(wfs_stub_block())[i] != (uint8_t)(0x40u + (uint8_t)(i & 0xFFu))) {
            mismatches++;
        }
    }
    expect_u32_eq(mismatches, 0u, "every byte written reads back");

    wfs_stub_teardown();
}

/* A write whose staging into the server's buffer fails sends no request, so
 * wfs_block_write_begin has nothing to hand back. That NULL must not pass for a
 * cache hit: the caller awaits nothing, calls take, and has to be told the write
 * did not happen. Reporting success there would leave a caller believing a block
 * it never wrote is on the device. */
static void test_a_write_that_cannot_be_staged_is_not_a_success(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wasmos_wasm_coroutine_t task;
    rt_ctx_t rt;
    uint32_t before;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "mount");

    before = wfs_stub_req_count;
    wfs_stub_fail_stage = 1;

    memset(&rt, 0, sizeof(rt));
    rt.block = vol.super.total_blocks - 1u;
    rt.pattern = 0x11u;
    expect_rc((wasmos_error_code_t)wfs_stub_run_task(&task, roundtrip_task, &rt),
              WASMOS_ERR_FS_BUFFER,
              "the task fails with the staging error");
    expect_u32_eq(wfs_stub_req_count, before, "and no request reached the device");

    wfs_stub_fail_stage = 0;
    wfs_stub_teardown();
}

/* Regression: 2026-08-28-wfs-generation-never-increments
 *
 * §4 makes `generation` the field that orders the primary superblock against its
 * backups: it increments on EVERY superblock write, and §5's scan takes the valid
 * copy carrying the highest one. Nothing incremented it. mkfs stamped 1 into the
 * primary and every backup, and it stayed 1 however many times the volume was
 * written -- so the field ordered nothing, and a backup adopted by the scan was
 * indistinguishable from a current primary. */
static void test_a_superblock_write_increments_the_generation(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_dirty_ctx_t dirty;
    wasmos_wasm_coroutine_t task;
    wfs_super_t parsed;
    uint64_t before;

    if (build_volume(VOL_16M, 4096u) != 0) {
        expect(0, "build a volume");
        return;
    }
    expect(run_mount(&ctx, &vol) == 0, "the fresh volume mounts");
    before = vol.super.generation;
    expect(before != 0u, "mkfs left a non-zero generation");

    memset(&dirty, 0, sizeof(dirty));
    dirty.vol = &vol;
    expect(wfs_stub_run_task(&task, wfs_mark_dirty_task, &dirty) == 0, "marking it dirty lands");

    /* Read back from the IMAGE: the point is what the next mount would see, not
     * what this one holds in memory. */
    memset(&parsed, 0, sizeof(parsed));
    expect_rc(wfs_super_parse(wfs_stub_image + WFS_SUPER_OFFSET, WFS_SUPER_SIZE, 0u, &parsed),
              WASMOS_ERR_NONE,
              "the superblock still verifies after the write");
    expect(parsed.generation == before + 1u, "and its generation advanced by one");
    expect(parsed.state == (uint32_t)WFS_STATE_DIRTY, "carrying the new state");

    wfs_stub_teardown();
}

/* Regression: 2026-08-28-wfs-backup-state-stale
 *
 * A backup superblock is written once, by mkfs, saying WFS_STATE_CLEAN. The live
 * volume goes DIRTY the moment it is mounted for writing. A mount that fell back
 * to a backup therefore read CLEAN, concluded no replay was owed, and served
 * metadata the journal had superseded -- the one outcome §15's state check exists
 * to prevent.
 *
 * Two things fix it. This case covers the first: the backups are refreshed when
 * the volume's STATE changes, so a scan finds a copy that agrees with the volume
 * it came from. */
static void test_a_backup_never_reports_a_stale_clean_state(void) {
    wfs_mount_ctx_t ctx;
    wfs_volume_t vol;
    wfs_dirty_ctx_t dirty;
    wasmos_wasm_coroutine_t task;
    wfs_super_t parsed;
    uint64_t backup_off;

    if (build_volume(VOL_132M, 4096u) != 0) {
        expect(0, "build a volume with two groups");
        return;
    }
    expect(g_layout.group_count >= 2u, "the fixture carries a backup");
    backup_off = wfs_super_backup_offset(4096u, 1u);

    expect(run_mount(&ctx, &vol) == 0, "the fresh volume mounts");
    memset(&dirty, 0, sizeof(dirty));
    dirty.vol = &vol;
    expect(wfs_stub_run_task(&task, wfs_mark_dirty_task, &dirty) == 0, "marking it dirty lands");

    /* The backup carries the state transition, sealed under its own block number
     * (§13) rather than the primary's location. */
    memset(&parsed, 0, sizeof(parsed));
    expect_rc(
        wfs_super_parse(
            wfs_stub_image + backup_off, WFS_SUPER_SIZE, WFS_BLOCKS_PER_GROUP(4096u), &parsed),
        WASMOS_ERR_NONE,
        "the refreshed backup verifies under its own location");
    expect(parsed.state == (uint32_t)WFS_STATE_DIRTY, "and reports the volume as dirty");

    /* The other half of the fix -- that a mount does not TRUST a backup's state
     * either -- is asserted in test_wfs_recover.c, where a committed transaction
     * can be left in the log for the replay to apply. Here it could only be
     * checked against an empty log, where "replayed nothing" and "never ran" look
     * identical. */

    wfs_stub_teardown();
}

static const wasmos_test_void_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_mount_reads_a_volume_mkfs_wrote),
    WASMOS_TEST_CASE(test_mount_requests_exactly_the_blocks_it_should),
    WASMOS_TEST_CASE(test_the_staged_block_is_a_cache),
    WASMOS_TEST_CASE(test_the_root_object_reads_back_as_mkfs_wrote_it),
    WASMOS_TEST_CASE(test_an_unallocated_object_is_refused),
    WASMOS_TEST_CASE(test_an_object_record_is_bound_to_its_slot),
    WASMOS_TEST_CASE(test_group_descriptors_read_back),
    WASMOS_TEST_CASE(test_mount_refuses_a_volume_with_a_bad_descriptor),
    WASMOS_TEST_CASE(test_mount_refuses_a_device_that_holds_no_volume),
    WASMOS_TEST_CASE(test_a_device_error_fails_the_mount),
    WASMOS_TEST_CASE(test_a_failed_send_fails_the_mount),
    WASMOS_TEST_CASE(test_a_dirty_volume_replays_and_stays_writable),
    WASMOS_TEST_CASE(test_every_block_size_mounts),
    WASMOS_TEST_CASE(test_a_damaged_primary_mounts_from_a_backup),
    WASMOS_TEST_CASE(test_the_backup_generation_is_adopted),
    WASMOS_TEST_CASE(test_a_volume_with_no_backup_reports_the_primary_failure),
    WASMOS_TEST_CASE(test_a_damaged_backup_is_not_adopted),
    WASMOS_TEST_CASE(test_the_highest_generation_is_preferred),
    WASMOS_TEST_CASE(test_a_superblock_write_increments_the_generation),
    WASMOS_TEST_CASE(test_a_backup_never_reports_a_stale_clean_state),
    WASMOS_TEST_CASE(test_a_written_block_reads_back),
    WASMOS_TEST_CASE(test_a_write_that_cannot_be_staged_is_not_a_success),
};

int main(void) {
    uint64_t seed = wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));

    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_wfs_mount: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_wfs_mount: %d checks passed\n", g_checks);
    return 0;
}
