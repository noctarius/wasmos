/* test_fat_read.c — how many block requests a file read costs (fat_op_read).
 *
 * Every block request crosses the same IPC chain (fs-fat -> partition manager
 * -> disk driver), so a read's cost is its request count far more than its byte
 * count. A zero-copy run may cover as many sectors as the disk holds
 * contiguously, up to WASMOS_BLOCK_ZC_MAX_SECTORS; clusters that follow one
 * another on disk are one run, and only a jump in the cluster chain or the cap
 * ends it.
 *
 * Regression: #512 -- every run stopped at the end of its cluster, so a read
 * cost one request per cluster however the file lay on disk. A 32 MB file on the
 * test ESP (8 KiB clusters) read at ~17 MB/s, against ~137 MB/s from WFS, which
 * sends whole extents.
 *
 * The volume is built in RAM and served synchronously, as in test_fat_dir.c:
 * every coroutine completes in one call. The zero-copy stub records each request
 * and copies from the image into the client buffer, moving at most
 * g_server_cap sectors, as a block server may.
 *
 * Geometry: 512-byte sectors, FOUR per cluster (2 KiB), so a 64 KiB request
 * spans 32 clusters and a run that stops at every cluster costs 32 times as
 * many requests. The cluster count forces FAT16.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos_driver_abi.h"

#include "fat_alloc.h"
#include "fat_block.h"
#include "fat_dir.h"
#include "fat_file.h"
#include "fat_geom.h"
#include "fat_types.h"

#define T_SECTOR 512u
#define T_SECTORS_PER_CLUSTER 4u
#define T_CLUSTER_BYTES (T_SECTOR * T_SECTORS_PER_CLUSTER)
#define T_RESERVED 1u
#define T_FAT_COUNT 1u
#define T_ROOT_ENTRIES 16u
#define T_FAT_SECTORS 20u
#define T_TOTAL_SECTORS 20000u

#define T_FAT_LBA T_RESERVED
#define T_ROOT_LBA (T_RESERVED + (T_FAT_COUNT * T_FAT_SECTORS))
#define T_FIRST_DATA_LBA (T_ROOT_LBA + 1u)

/* CONTIG.BIN: 40 clusters in a row, 80 KiB -- more than one request carries. */
#define T_CONTIG_FIRST 100u
#define T_CONTIG_CLUSTERS 40u
/* FRAG.BIN: runs of 16, 8 and 1 clusters, each somewhere else on disk. */
static const uint16_t FRAG_RUNS[][2] = {{200u, 16u}, {300u, 8u}, {400u, 1u}};
#define T_FRAG_CLUSTERS 25u
/* TAIL.BIN: 10 clusters in a row whose last 300 bytes are not part of the file,
 * so the read ends inside a sector. */
#define T_TAIL_FIRST 500u
#define T_TAIL_CLUSTERS 10u
#define T_TAIL_SIZE (T_TAIL_CLUSTERS * T_CLUSTER_BYTES - 300u)

static uint8_t* g_image;
static uint32_t g_image_sectors;

static uint8_t* image_sector(uint32_t lba) {
    assert(lba < g_image_sectors);
    return g_image + ((size_t)lba * T_SECTOR);
}

/* --- The block layer, in RAM. --- */

uint8_t* fat_block_sector(fat_block_t* blk) {
    return blk->sector;
}

fat_r_t fat_need_sector(fat_block_t* blk, uint32_t lba) {
    if (lba >= g_image_sectors) {
        return FAT_R_ERR;
    }
    memcpy(blk->sector, image_sector(lba), T_SECTOR);
    blk->loaded_lba = lba;
    return FAT_R_DONE;
}

fat_r_t fat_block_write(fat_block_t* blk, uint32_t lba) {
    if (lba >= g_image_sectors) {
        return FAT_R_ERR;
    }
    memcpy(image_sector(lba), blk->sector, T_SECTOR);
    blk->loaded_lba = lba;
    return FAT_R_DONE;
}

void fat_block_set_free_count(fat_block_t* blk, uint32_t count) {
    if (blk) {
        blk->free_count = count;
        blk->free_count_valid = 1;
    }
}

int fat_block_set_sector_bytes(fat_block_t* blk, uint32_t bytes) {
    if (!blk || bytes < FAT_SECTOR_SIZE || bytes > FAT_MAX_SECTOR_BYTES ||
        (bytes % FAT_SECTOR_SIZE) != 0) {
        return -1;
    }
    blk->sector_bytes = bytes;
    return 0;
}

void fat_block_invalidate(fat_block_t* blk) {
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
}

/* The code the last failed step named: what fs-fat answers the READ with. */
static int32_t g_block_err;

void fat_block_set_err(fat_block_t* blk, int32_t err) {
    (void)blk;
    g_block_err = err;
}

/* The client's transfer buffer. */
#define XFER_CAP (128u * 1024u)
static uint8_t g_xfer[XFER_CAP];

/* The zero-copy path: every request is recorded, and at most g_server_cap of
 * the sectors asked for are moved -- what the block server reports, and what the
 * driver must advance by. */
#define MAX_REQUESTS 256u
static struct {
    uint32_t lba;
    uint32_t count;
} g_requests[MAX_REQUESTS];
static uint32_t g_request_count;
static uint32_t g_server_cap;
static uint32_t g_direct_sectors;
/* The first request the server refuses, moving nothing: the destination it
 * refuses is the client's buffer, so every later direct request is refused too. */
static uint32_t g_server_refuse_from;
/* Grants of the client's buffer to the block server, made and dropped. */
static uint32_t g_reborrows;
static uint32_t g_unborrows;

uint32_t fat_block_direct_sectors(const fat_block_t* blk) {
    (void)blk;
    return g_direct_sectors;
}

int32_t fat_block_server_endpoint(const fat_block_t* blk) {
    (void)blk;
    return 42;
}

fat_r_t fat_block_read_direct(fat_block_t* blk, uint32_t lba, uint32_t count, int32_t buffer_id,
                              int32_t borrow_id, uint32_t dst_offset) {
    uint32_t moved = count < g_server_cap ? count : g_server_cap;

    if (g_request_count >= g_server_refuse_from) {
        moved = 0u;
    }
    (void)blk;
    (void)buffer_id;
    (void)borrow_id;
    assert(g_request_count < MAX_REQUESTS);
    g_requests[g_request_count].lba = lba;
    g_requests[g_request_count].count = count;
    g_request_count++;
    if (count == 0u || count > WASMOS_BLOCK_ZC_MAX_SECTORS || lba + count > g_image_sectors ||
        dst_offset + count * T_SECTOR > XFER_CAP) {
        return FAT_R_ERR;
    }
    memcpy(g_xfer + dst_offset, image_sector(lba), (size_t)moved * T_SECTOR);
    g_direct_sectors = moved;
    return FAT_R_DONE;
}

int32_t wasmos_xfer_buffer_size(void) {
    return (int32_t)XFER_CAP;
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    (void)buffer_id;
    if (len < 0 || offset < 0 || (uint32_t)offset + (uint32_t)len > XFER_CAP) {
        return -1;
    }
    memcpy(dst, g_xfer + offset, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id;
    if (len < 0 || offset < 0 || (uint32_t)offset + (uint32_t)len > XFER_CAP) {
        return -1;
    }
    memcpy(g_xfer + offset, src, (size_t)len);
    return 0;
}

/* A positive borrow: the zero-copy path is armed for every read. */
int32_t wasmos_xfer_buffer_reborrow(int32_t grantee, int32_t borrow_id, int32_t flags) {
    (void)grantee;
    (void)borrow_id;
    (void)flags;
    g_reborrows++;
    return 77;
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow_id) {
    if (borrow_id == 77) {
        g_unborrows++;
    }
    return 0;
}

int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    (void)dest;
    (void)src;
    (void)type;
    (void)request_id;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    return 0;
}

int32_t wasmos_sched_yield(void) {
    return 0;
}

/* --- The volume. --- */

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put32(uint8_t* p, uint32_t v) {
    put16(p, (uint16_t)(v & 0xFFFFu));
    put16(p + 2, (uint16_t)(v >> 16));
}

static void fat_set(uint16_t cluster, uint16_t value) {
    uint32_t offset = (uint32_t)cluster * 2u;
    put16(image_sector(T_FAT_LBA + (offset / T_SECTOR)) + (offset % T_SECTOR), value);
}

static void put_dirent(uint32_t index, const char* name, uint16_t cluster, uint32_t size) {
    uint8_t* slot = image_sector(T_ROOT_LBA) + ((size_t)index * 32u);

    memset(slot, 0, 32);
    memcpy(slot, name, 11);
    slot[11] = 0x20;
    put16(slot + 26, cluster);
    put32(slot + 28, size);
}

/* The byte at `offset` of the file seeded `seed`: varies with the sector and
 * the cluster, so a sector read from the wrong place cannot match. */
static uint8_t content(uint32_t seed, uint32_t offset) {
    return (uint8_t)(seed * 31u + offset * 7u + offset / T_SECTOR * 13u + offset / 251u);
}

/* Chain `clusters` (a run list) into one file and fill it with its content. */
static void lay_file(const uint16_t (*runs)[2], uint32_t run_count, uint32_t seed) {
    uint32_t offset = 0;
    uint16_t prev = 0;

    for (uint32_t r = 0; r < run_count; ++r) {
        for (uint16_t i = 0; i < runs[r][1]; ++i) {
            uint16_t cluster = (uint16_t)(runs[r][0] + i);
            uint8_t* data = image_sector(T_FIRST_DATA_LBA + (cluster - 2u) * T_SECTORS_PER_CLUSTER);
            for (uint32_t b = 0; b < T_CLUSTER_BYTES; ++b) {
                data[b] = content(seed, offset + b);
            }
            offset += T_CLUSTER_BYTES;
            if (prev != 0) {
                fat_set(prev, cluster);
            }
            prev = cluster;
        }
    }
    fat_set(prev, 0xFFFFu);
}

static void build_volume(void) {
    static const uint16_t contig[][2] = {{T_CONTIG_FIRST, T_CONTIG_CLUSTERS}};
    static const uint16_t tail[][2] = {{T_TAIL_FIRST, T_TAIL_CLUSTERS}};
    uint8_t* boot;

    g_image = calloc(T_TOTAL_SECTORS, T_SECTOR);
    assert(g_image != NULL);
    g_image_sectors = T_TOTAL_SECTORS;

    boot = image_sector(0);
    boot[0] = 0xEB;
    boot[1] = 0x3C;
    boot[2] = 0x90;
    memcpy(boot + 3, "WASMOSFT", 8);
    put16(boot + 11, (uint16_t)T_SECTOR);
    boot[13] = (uint8_t)T_SECTORS_PER_CLUSTER;
    put16(boot + 14, (uint16_t)T_RESERVED);
    boot[16] = (uint8_t)T_FAT_COUNT;
    put16(boot + 17, (uint16_t)T_ROOT_ENTRIES);
    put16(boot + 19, (uint16_t)T_TOTAL_SECTORS);
    boot[21] = 0xF8;
    put16(boot + 22, (uint16_t)T_FAT_SECTORS);
    put16(boot + 510, 0xAA55);

    fat_set(0, 0xFFF8u);
    fat_set(1, 0xFFFFu);
    lay_file(contig, 1, 1);
    lay_file(FRAG_RUNS, sizeof(FRAG_RUNS) / sizeof(FRAG_RUNS[0]), 2);
    lay_file(tail, 1, 3);
    put_dirent(0, "CONTIG  BIN", T_CONTIG_FIRST, T_CONTIG_CLUSTERS * T_CLUSTER_BYTES);
    put_dirent(1, "FRAG    BIN", FRAG_RUNS[0][0], T_FRAG_CLUSTERS * T_CLUSTER_BYTES);
    put_dirent(2, "TAIL    BIN", T_TAIL_FIRST, T_TAIL_SIZE);
}

static void mount_volume(fat_mount_t* mnt, fat_block_t* blk) {
    fat_r_t r;

    memset(blk, 0, sizeof(*blk));
    blk->loaded_lba = FAT_BLOCK_NO_LBA;
    fat_mount_init(mnt, 0u);
    r = fat_geom_mount_step(mnt, blk);
    assert(r == FAT_R_DONE && fat_mount_ready(mnt));
    assert(mnt->fat_type == FAT_TYPE_16 && mnt->sectors_per_cluster == T_SECTORS_PER_CLUSTER);
    assert(fat_first_data_lba(mnt) == T_FIRST_DATA_LBA);
}

/* --- Reading. --- */

static fat_block_t g_blk;
static fat_mount_t g_mnt;
static fat_open_pool_t g_pool;

/* Open `path` (8.3, root) and seat its cursor at offset 0; the fd, or -1. */
static int32_t open_file(const char* path) {
    fat_resolve_ctx_t r;
    fat_reposition_ctx_t repos;
    fat_open_file_t* file;
    int32_t fd = -1;

    memset(&r, 0, sizeof(r));
    r.path = path;
    r.source = -1;
    if (fat_resolve_path(&r, &g_blk, &g_mnt) != FAT_R_DONE || !r.found.valid) {
        return -1;
    }
    if (fat_open_file_alloc(&g_pool, -1, &fd) != 0) {
        return -1;
    }
    file = fat_open_file_for_fd(&g_pool, -1, fd);
    memset(file, 0, sizeof(*file));
    file->in_use = 1;
    file->owner = -1;
    file->flags = 0; /* read access */
    file->first_cluster = r.found.cluster;
    file->size = r.found.size;
    file->capacity = r.found.size;
    memset(&repos, 0, sizeof(repos));
    repos.file = file;
    repos.offset = 0;
    repos.limit = file->capacity;
    if (fat_reposition_open_file(&repos, &g_blk, &g_mnt) != FAT_R_DONE) {
        return -1;
    }
    return fd;
}

static void close_file(int32_t fd) {
    fat_open_file_t* file = fat_open_file_for_fd(&g_pool, -1, fd);
    if (file) {
        file->in_use = 0;
    }
}

/* One READ of `len` bytes at the file's cursor through fat_op_read; the bytes
 * delivered, or -1. */
static int32_t read_op(int32_t fd, uint32_t len) {
    fat_op_ctx_t op;

    memset(g_xfer, 0, sizeof(g_xfer));
    memset(&op, 0, sizeof(op));
    g_block_err = 0;
    op.source = -1;
    op.owner = -1;
    op.request_id = 1;
    op.arg0 = fd;
    op.arg1 = (int32_t)len;
    op.arg2 = 1;
    op.arg3 = 9; /* the client's borrow, which the driver reborrows to the block server */
    if (fat_op_read(&op, &g_blk, &g_mnt, &g_pool) != FAT_R_DONE) {
        printf("    the READ failed with error %d\n", g_block_err);
        return -1;
    }
    return op.resp_arg0;
}

/* Whether g_xfer[0..len) holds the file's bytes from `offset`. */
static int content_matches(uint32_t seed, uint32_t offset, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        if (g_xfer[i] != content(seed, offset + i)) {
            printf("    byte %u of the read (file offset %u) is wrong\n", i, offset + i);
            return 0;
        }
    }
    return 1;
}

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s\n", (what));                                                         \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static void reset_requests(uint32_t server_cap) {
    g_request_count = 0;
    g_server_cap = server_cap;
    g_server_refuse_from = UINT32_MAX;
    g_reborrows = 0;
    g_unborrows = 0;
}

/* --- Cases. --- */

/* 40 clusters in a row are 160 sectors: one full request of
 * WASMOS_BLOCK_ZC_MAX_SECTORS and one of the rest. */
static void test_contiguous_clusters_are_one_run(void) {
    const uint32_t bytes = T_CONTIG_CLUSTERS * T_CLUSTER_BYTES;
    const uint32_t sectors = bytes / T_SECTOR;
    int32_t fd = open_file("/CONTIG.BIN");

    CHECK(fd >= 0, "CONTIG.BIN opens");
    reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
    CHECK(read_op(fd, bytes) == (int32_t)bytes, "the whole file is read");
    CHECK(content_matches(1, 0, bytes), "every byte of the contiguous file is right");
    printf("    contiguous: %u requests\n", g_request_count);
    CHECK(g_request_count ==
              (sectors + WASMOS_BLOCK_ZC_MAX_SECTORS - 1u) / WASMOS_BLOCK_ZC_MAX_SECTORS,
          "contiguous clusters are read in requests as large as one may carry");
    CHECK(g_requests[0].lba == T_FIRST_DATA_LBA + (T_CONTIG_FIRST - 2u) * T_SECTORS_PER_CLUSTER &&
              g_requests[0].count == WASMOS_BLOCK_ZC_MAX_SECTORS,
          "the first request starts at the file and is a full one");
    /* The read ended at the end of the file, on a cluster boundary: the cursor
     * is in the file's last cluster, past its last sector, like any read that
     * ends a cluster -- not left in a cluster the run passed through. */
    fat_open_file_t* file = fat_open_file_for_fd(&g_pool, -1, fd);
    CHECK(file != NULL && file->current_cluster == T_CONTIG_FIRST + T_CONTIG_CLUSTERS - 1u &&
              file->current_sector == T_SECTORS_PER_CLUSTER &&
              file->file_lba == T_FIRST_DATA_LBA + (T_CONTIG_FIRST + T_CONTIG_CLUSTERS - 3u) *
                                                       T_SECTORS_PER_CLUSTER,
          "the cursor follows a read that ends the file");
    close_file(fd);
}

/* A jump in the chain ends a run: 16 + 8 + 1 clusters are three requests. */
static void test_a_jump_in_the_chain_ends_the_run(void) {
    const uint32_t bytes = T_FRAG_CLUSTERS * T_CLUSTER_BYTES;
    int32_t fd = open_file("/FRAG.BIN");

    CHECK(fd >= 0, "FRAG.BIN opens");
    reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
    CHECK(read_op(fd, bytes) == (int32_t)bytes, "the whole file is read");
    CHECK(content_matches(2, 0, bytes), "every byte of the fragmented file is right");
    printf("    fragmented: %u requests\n", g_request_count);
    CHECK(g_request_count == 3u, "one request per contiguous run");
    for (uint32_t r = 0; r < 3u && r < g_request_count; ++r) {
        CHECK(g_requests[r].lba ==
                      T_FIRST_DATA_LBA + (FRAG_RUNS[r][0] - 2u) * T_SECTORS_PER_CLUSTER &&
                  g_requests[r].count == FRAG_RUNS[r][1] * T_SECTORS_PER_CLUSTER,
              "each request covers exactly its run");
    }
    close_file(fd);
}

/* A server that moves fewer sectors than asked: the driver continues from what
 * was moved, crossing clusters inside the run, and every byte still lands. */
static void test_a_short_transfer_continues_inside_the_run(void) {
    const uint32_t bytes = T_CONTIG_CLUSTERS * T_CLUSTER_BYTES;
    const uint32_t sectors = bytes / T_SECTOR;
    /* Six clusters a request, then five sectors: a transfer that stops in the
     * middle of a cluster, so the next request starts inside it. */
    const uint32_t caps[] = {6u * T_SECTORS_PER_CLUSTER, 5u};

    for (uint32_t c = 0; c < sizeof(caps) / sizeof(caps[0]); ++c) {
        int32_t fd = open_file("/CONTIG.BIN");
        CHECK(fd >= 0, "CONTIG.BIN opens");
        reset_requests(caps[c]);
        CHECK(read_op(fd, bytes) == (int32_t)bytes, "the whole file is read");
        CHECK(content_matches(1, 0, bytes), "every byte lands although each request moved less");
        printf("    short transfers of %u sectors: %u requests\n", caps[c], g_request_count);
        CHECK(g_request_count == (sectors + caps[c] - 1u) / caps[c],
              "each request starts where the last one's transfer ended");
        close_file(fd);
    }
}

/* A read that starts inside a sector stages that sector, then runs whole
 * sectors directly; one that ends inside a sector stages the last. */
static void test_partial_sectors_at_either_end(void) {
    int32_t fd = open_file("/FRAG.BIN");
    int32_t tail_fd;

    CHECK(fd >= 0, "FRAG.BIN opens");
    reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
    CHECK(read_op(fd, 100u) == 100, "a 100-byte read");
    CHECK(content_matches(2, 0, 100u), "its bytes are right");
    reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
    CHECK(read_op(fd, 20000u) == 20000, "the read after it");
    CHECK(content_matches(2, 100u, 20000u), "continues at byte 100 with the right bytes");
    /* Bytes 100..20099: the rest of sector 0 and the partial sector 39 are
     * staged; sectors 1..38 lie in the first 16-cluster run, so one request. */
    printf("    after a mid-sector start: %u requests\n", g_request_count);
    CHECK(g_request_count == 1u, "the whole sectors after a partial one are one request");
    close_file(fd);

    tail_fd = open_file("/TAIL.BIN");
    CHECK(tail_fd >= 0, "TAIL.BIN opens");
    reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
    CHECK(read_op(tail_fd, XFER_CAP) == (int32_t)T_TAIL_SIZE, "a read past the end is short");
    CHECK(content_matches(3, 0, T_TAIL_SIZE), "the file up to its last byte is right");
    printf("    tail: %u requests\n", g_request_count);
    CHECK(g_request_count == 1u, "the whole sectors of a contiguous file are one request");
    close_file(tail_fd);
}

/* Regression: #1105 -- a READ whose direct transfer was armed (the client's
 * buffer reborrowed to the block server) and which the server then refused, or
 * which moved nothing, failed with WASMOS_ERR_FS_IO, although the same sectors
 * read through the block buffer. The refusal is of the destination, not the
 * blocks: the read drops its grant and stages the rest. Refused at the first
 * request, and after one direct run has landed. */
static void test_a_refused_armed_direct_read_stages_the_rest(void) {
    const uint32_t bytes = T_CONTIG_CLUSTERS * T_CLUSTER_BYTES;
    const uint32_t refuse_from[] = {0u, 1u};

    for (uint32_t c = 0; c < sizeof(refuse_from) / sizeof(refuse_from[0]); ++c) {
        int32_t fd = open_file("/CONTIG.BIN");
        CHECK(fd >= 0, "CONTIG.BIN opens");
        reset_requests(WASMOS_BLOCK_ZC_MAX_SECTORS);
        g_server_refuse_from = refuse_from[c];
        CHECK(read_op(fd, bytes) == (int32_t)bytes,
              "the whole file is read although the server refused its direct transfer");
        CHECK(content_matches(1, 0, bytes), "every byte is right");
        printf(
            "    refused from request %u: %u direct requests\n", refuse_from[c], g_request_count);
        CHECK(g_request_count == refuse_from[c] + 1u, "no direct request follows the refused one");
        CHECK(g_reborrows == 1u && g_unborrows == 1u, "the grant the server refused is dropped");
        close_file(fd);
    }
}

int main(void) {
    build_volume();
    mount_volume(&g_mnt, &g_blk);
    memset(&g_pool, 0, sizeof(g_pool));

    test_contiguous_clusters_are_one_run();
    test_a_jump_in_the_chain_ends_the_run();
    test_a_short_transfer_continues_inside_the_run();
    test_partial_sectors_at_either_end();
    test_a_refused_armed_direct_read_stages_the_rest();

    free(g_image);
    if (g_failures != 0) {
        printf("test_fat_read: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_fat_read: ok\n");
    return 0;
}
