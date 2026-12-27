/* test_fat_image.c — drive fs_fat against a FAT image built by the PLATFORM's
 * formatter, then hand the modified image back for external checking.
 *
 * Every other FAT test in this tree writes its own BPB, so it can only show
 * that the driver agrees with this repository's reading of the specification.
 * This one is fed mkfs.vfat / newfs_msdos output
 * (tests/unit/fixtures/make_fat_images.sh) and its mutations are checked
 * afterwards by fsck.vfat / fsck_msdos and by mounting the result on the host
 * (scripts/run_fat_image_test.sh). A disagreement between us and a real
 * implementation therefore surfaces as a failure instead of as agreement with
 * ourselves.
 *
 * The image is read into memory, driven synchronously, and written back — so
 * the file this exits with is the one the driver produced, byte for byte.
 *
 * Usage: test_fat_image <image> <fat16|fat32> [lfn]
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fat_alloc.h"
#include "fat_block.h"
#include "fat_dir.h"
#include "fat_file.h"
#include "fat_geom.h"
#include "fat_types.h"

/* fat_types.h brings wasmos/api.h, so the stubs below are checked against the
 * real host-call declarations. */

/* --- The image, in memory. --- */

static uint8_t* g_image;
static uint32_t g_image_sectors;
static uint32_t g_sector_bytes = 512u;

static uint8_t* image_sector(uint32_t lba) {
    assert(lba < g_image_sectors);
    return g_image + ((size_t)lba * g_sector_bytes);
}

uint8_t* fat_block_sector(fat_block_t* blk) {
    return blk->sector;
}

fat_r_t fat_need_sector(fat_block_t* blk, uint32_t lba) {
    if (lba >= g_image_sectors) {
        return FAT_R_ERR;
    }
    memcpy(blk->sector, image_sector(lba), g_sector_bytes);
    blk->loaded_lba = lba;
    return FAT_R_DONE;
}

fat_r_t fat_block_write(fat_block_t* blk, uint32_t lba) {
    if (lba >= g_image_sectors) {
        return FAT_R_ERR;
    }
    memcpy(image_sector(lba), blk->sector, g_sector_bytes);
    blk->loaded_lba = lba;
    return FAT_R_DONE;
}

/* The harness serves whole sectors from RAM, so the transfer size the driver
 * asks for is recorded rather than acted on -- but it is validated the same way,
 * so a mount that set a size the real layer would refuse fails here too. */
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

void fat_block_set_err(fat_block_t* blk, int32_t err) {
    (void)blk;
    (void)err;
}

/* The client data path, which this harness does not model.  Aborting rather
 * than returning a plausible value keeps a stray case from asserting against a
 * fiction. */
#define XFER_CAP 4096u
static uint8_t g_xfer[XFER_CAP];

/* The zero-copy read passthrough, modelled so fat_op_read can be driven.  The
 * real block server writes the client's buffer itself; here the image is the
 * source and g_xfer is that buffer, which is the same shape from the driver's
 * point of view: nothing lands in the staging sector, and the caller advances
 * by the sector count the server reports rather than the one it asked for. */
static uint32_t g_direct_sectors;

uint32_t fat_block_direct_sectors(const fat_block_t* blk) {
    (void)blk;
    return g_direct_sectors;
}

int32_t fat_block_server_endpoint(const fat_block_t* blk) {
    (void)blk;
    return 42; /* any valid endpoint: the harness reborrows to nothing */
}

fat_r_t fat_block_read_direct(fat_block_t* blk, uint32_t lba, uint32_t count, int32_t buffer_id,
                              int32_t borrow_id, uint32_t dst_offset) {
    uint32_t bytes;

    (void)blk;
    (void)buffer_id;
    (void)borrow_id;
    if (count == 0u || lba + count > g_image_sectors) {
        return FAT_R_ERR;
    }
    bytes = count * g_sector_bytes;
    if (dst_offset + bytes > XFER_CAP) {
        return FAT_R_ERR;
    }
    memcpy(g_xfer + dst_offset, image_sector(lba), bytes);
    g_direct_sectors = count;
    return FAT_R_DONE;
}

/* The client transfer buffer, modelled for real.
 *
 * This became possible when abi/hostcalls.yaml gave `dst`/`src` a `c_type` of
 * void*: the address now crosses as a POINTER, which is 32-bit on wasm32 (so
 * the wasm import signature is unchanged, still an i32) and 64-bit here. While
 * it was declared int32_t a host pointer did not survive the call, which is why
 * fat_op_read/fat_op_write used to be stubbed out with aborts. */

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

int32_t wasmos_xfer_buffer_reborrow(int32_t grantee, int32_t borrow_id, int32_t flags) {
    (void)grantee;
    (void)borrow_id;
    (void)flags;
    return 0;
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow_id) {
    (void)borrow_id;
    return 0;
}

int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

/* READDIR writes its listing into the client's buffer, which here is g_xfer;
 * copied to g_stream so a case can assert on it as text. */
#define STREAM_CAP 8192u
static char g_stream[STREAM_CAP];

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

/* Content the external checker compares against byte for byte; keep these in
 * step with scripts/run_fat_image_test.sh, which greps for the same strings. */
#define HELLO_TEXT "written by the wasmos fs_fat driver\n"
#define MODIFIED_TEXT "MODIFIED by fs_fat\n"
#define INNER_TEXT "nested content\n"
/* Larger than one cluster at the fixture's one-sector clusters, so writing and
 * reading it both walk the chain. */
#define BIG_LEN 1500u /* < XFER_CAP: fat_op_write clamps to the client buffer */

/* --- Harness. --- */

static int g_failures;
static const char* g_image_path;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s: %s\n", g_image_path, (what));                                       \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static int load_image(const char* path) {
    FILE* f = fopen(path, "rb");
    long len;

    if (!f) {
        printf("  FAIL cannot open %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) {
        fclose(f);
        printf("  FAIL empty image %s\n", path);
        return -1;
    }
    g_image = malloc((size_t)len);
    assert(g_image != NULL);
    if (fread(g_image, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        printf("  FAIL short read on %s\n", path);
        return -1;
    }
    fclose(f);
    g_image_sectors = (uint32_t)((size_t)len / g_sector_bytes);
    return 0;
}

static int store_image(const char* path) {
    FILE* f = fopen(path, "r+b");
    size_t bytes = (size_t)g_image_sectors * g_sector_bytes;

    if (!f) {
        printf("  FAIL cannot reopen %s for write\n", path);
        return -1;
    }
    if (fwrite(g_image, 1, bytes, f) != bytes) {
        fclose(f);
        printf("  FAIL short write on %s\n", path);
        return -1;
    }
    fclose(f);
    return 0;
}

/* Resolve `path`, reporting the outcome under `what`. */
static int resolve_ok(fat_block_t* blk, const fat_mount_t* mnt, const char* path,
                      fat_dir_entry_info_t* out) {
    fat_resolve_ctx_t r;
    fat_r_t rc;

    memset(&r, 0, sizeof(r));
    r.path = path;
    r.source = -1;
    rc = fat_resolve_path(&r, blk, mnt);
    if (rc != FAT_R_DONE || !r.found.valid) {
        return 0;
    }
    if (out) {
        *out = r.found;
    }
    return 1;
}

/* --- File contents, through the driver's own op entry point. ---
 *
 * fat_op_write is driven directly now. It used to be unreachable from a 64-bit
 * host because it hands the client buffer to wasmos_xfer_buffer_read as an
 * address, and while that parameter was declared int32_t a host pointer did not
 * survive it. Giving the parameter a `c_type` of void* in abi/hostcalls.yaml
 * fixed that without touching the wire format: a pointer is 32 bits on wasm32,
 * so the import is still an i32 there.
 *
 * So the whole path runs here: request parsing, the buffer-size clamp, capacity
 * growth, the partial-sector merge, the chain walk and the size write-back. */

/* Populate `file` from a resolved entry, deriving capacity from the chain. */
static int open_resolved(fat_block_t* blk, const fat_mount_t* mnt, const fat_dir_entry_info_t* info,
                         fat_open_file_t* file) {
    fat_chainwalk_ctx_t walk;
    fat_reposition_ctx_t repos;
    uint32_t cluster_bytes = (uint32_t)mnt->sectors_per_cluster * mnt->bytes_per_sector;

    memset(file, 0, sizeof(*file));
    file->in_use = 1;
    file->owner = -1;
    file->first_cluster = info->cluster;
    file->size = info->size;
    file->dir_lba = info->dir_lba;
    file->dir_sector = info->dir_sector;
    file->dir_index = info->dir_index;

    if (info->cluster < 2) {
        file->capacity = 0;
        return 0;
    }
    memset(&walk, 0, sizeof(walk));
    walk.cluster = info->cluster;
    if (fat_chain_walk(&walk, blk, mnt) != FAT_R_DONE) {
        return -1;
    }
    file->capacity = walk.hops * cluster_bytes;

    /* Seat the cursor at offset 0. fat_op_write refuses a slot whose
     * current_cluster/file_lba are unset (it reports WASMOS_ERR_FS_CORRUPT), and
     * the reactor's own fat_op_open establishes them the same way -- a file that
     * already has enough capacity never reaches fat_ensure_open_file_capacity's
     * repositioning path, so populating the slot is not enough on its own. */
    memset(&repos, 0, sizeof(repos));
    repos.file = file;
    repos.offset = 0;
    repos.limit = file->capacity;
    if (fat_reposition_open_file(&repos, blk, mnt) != FAT_R_DONE) {
        return -1;
    }
    return 0;
}

/* Open `path` through fat_op_open, which is the only way the O_CREAT / O_TRUNC
 * / O_APPEND handling runs at all -- constructing an open-file slot by hand
 * skips it. Returns the fd, or -1. */
static int32_t open_via_op(fat_block_t* blk, const fat_mount_t* mnt, fat_open_pool_t* pool,
                           const char* path, int32_t flags) {
    fat_op_ctx_t op;
    uint32_t path_len = (uint32_t)strlen(path);

    if (path_len + 1u > XFER_CAP) {
        return -1;
    }
    memcpy(g_xfer, path, path_len + 1u);

    memset(&op, 0, sizeof(op));
    op.source = -1;
    op.owner = -1;
    op.request_id = 1;
    op.arg0 = (int32_t)path_len; /* path length */
    op.arg1 = flags;             /* access mode + O_CREAT/O_TRUNC/O_APPEND */
    op.arg2 = 1;                 /* client buffer holding the path */
    if (fat_op_open(&op, blk, mnt, pool) != FAT_R_DONE) {
        return -1;
    }
    return op.fd;
}

/* Write `len` bytes of `data` at offset 0 of an ALREADY-OPEN fd. */
static int write_fd_content(fat_block_t* blk, const fat_mount_t* mnt, fat_open_pool_t* pool,
                            int32_t fd, const uint8_t* data, uint32_t len) {
    fat_op_ctx_t op;

    if (len > XFER_CAP) {
        return -1;
    }
    memcpy(g_xfer, data, len);
    memset(&op, 0, sizeof(op));
    op.source = -1;
    op.owner = -1;
    op.request_id = 1;
    op.arg0 = fd;
    op.arg1 = (int32_t)len;
    op.arg2 = 1;
    if (fat_op_write(&op, blk, mnt, pool) != FAT_R_DONE) {
        return -1;
    }
    return op.resp_arg0 == (int32_t)len ? 0 : -1;
}

/* Write `len` bytes of `data` at offset 0 of `path` by driving fat_op_write,
 * exactly as the reactor does: stage the bytes in the client buffer, point an
 * open-file slot at the resolved entry, and issue the op. */
static int write_file_content(fat_block_t* blk, const fat_mount_t* mnt, fat_open_pool_t* pool,
                              const char* path, const uint8_t* data, uint32_t len) {
    fat_dir_entry_info_t info;
    fat_open_file_t* file;
    fat_op_ctx_t op;
    int32_t fd = -1;

    if (len > XFER_CAP) {
        return -1;
    }
    if (!resolve_ok(blk, mnt, path, &info)) {
        return -1;
    }
    if (fat_open_file_alloc(pool, -1, &fd) != 0) {
        return -1;
    }
    file = fat_open_file_for_fd(pool, -1, fd);
    if (!file) {
        return -1;
    }
    if (open_resolved(blk, mnt, &info, file) != 0) {
        return -1;
    }
    file->owner = -1;
    file->flags = 1; /* write access; fat_op_write refuses anything else */

    memcpy(g_xfer, data, len);

    memset(&op, 0, sizeof(op));
    op.source = -1;
    op.owner = -1;
    op.request_id = 1;
    op.arg0 = fd;           /* the open file */
    op.arg1 = (int32_t)len; /* byte count */
    op.arg2 = 1;            /* client buffer id */
    if (fat_op_write(&op, blk, mnt, pool) != FAT_R_DONE) {
        file->in_use = 0;
        return -1;
    }
    file->in_use = 0;
    return op.resp_arg0 == (int32_t)len ? 0 : -1;
}

/* Read `len` bytes from offset 0 of `path` by driving fat_op_read -- the real
 * entry point, including its zero-copy whole-sector passthrough and the
 * bounce-through-the-staging-sector path for partial sectors. */
static int read_via_op(fat_block_t* blk, const fat_mount_t* mnt, fat_open_pool_t* pool,
                       const char* path, uint8_t* out, uint32_t len) {
    fat_dir_entry_info_t info;
    fat_open_file_t* file;
    fat_op_ctx_t op;
    int32_t fd = -1;

    if (len > XFER_CAP) {
        return -1;
    }
    if (!resolve_ok(blk, mnt, path, &info)) {
        return -1;
    }
    if (fat_open_file_alloc(pool, -1, &fd) != 0) {
        return -1;
    }
    file = fat_open_file_for_fd(pool, -1, fd);
    if (!file || open_resolved(blk, mnt, &info, file) != 0) {
        return -1;
    }
    file->owner = -1;
    file->flags = 0; /* read access */

    memset(g_xfer, 0, XFER_CAP);
    memset(&op, 0, sizeof(op));
    op.source = -1;
    op.owner = -1;
    op.request_id = 1;
    op.arg0 = fd;
    op.arg1 = (int32_t)len;
    op.arg2 = 1;
    if (fat_op_read(&op, blk, mnt, pool) != FAT_R_DONE) {
        file->in_use = 0;
        return -1;
    }
    file->in_use = 0;
    if (op.resp_arg0 != (int32_t)len) {
        return -1;
    }
    memcpy(out, g_xfer, len);
    return 0;
}

/* Read `len` bytes from offset 0 of `path` back through the chain, so the
 * driver's own view is checked before the external tools see the image. */
static int read_file_content(fat_block_t* blk, const fat_mount_t* mnt, const char* path,
                             uint8_t* out, uint32_t len) {
    fat_dir_entry_info_t info;
    fat_open_file_t file;
    fat_reposition_ctx_t repos;
    uint32_t done = 0;

    if (!resolve_ok(blk, mnt, path, &info)) {
        return -1;
    }
    if (open_resolved(blk, mnt, &info, &file) != 0) {
        return -1;
    }
    while (done < len) {
        uint32_t sector_offset;
        uint32_t chunk;

        memset(&repos, 0, sizeof(repos));
        repos.file = &file;
        repos.offset = done;
        repos.limit = file.capacity;
        if (fat_reposition_open_file(&repos, blk, mnt) != FAT_R_DONE) {
            return -1;
        }
        sector_offset = done % mnt->bytes_per_sector;
        chunk = mnt->bytes_per_sector - sector_offset;
        if (chunk > len - done) {
            chunk = len - done;
        }
        if (fat_need_sector(blk, file.file_lba + file.current_sector) != FAT_R_DONE) {
            return -1;
        }
        memcpy(out + done, fat_block_sector(blk) + sector_offset, chunk);
        done += chunk;
    }
    return 0;
}

int main(int argc, char** argv) {
    fat_mount_t mnt;
    fat_block_t blk;
    fat_dir_entry_info_t info;
    fat_create_ctx_t create;
    fat_mkdir_ctx_t mkdir_ctx;
    fat_remove_ctx_t remove_ctx;
    fat_rename_ctx_t rename_ctx;
    uint32_t rename_cluster;
    uint32_t rename_size;
    fat_op_ctx_t op;
    fat_open_pool_t pool;
    int32_t trunc_fd;
    uint8_t readback[256];
    static uint8_t big[BIG_LEN];
    static uint8_t bigback[BIG_LEN];
    uint32_t i;
    fat_r_t rc;
    const char* want_type;
    int want_lfn;

    if (argc < 3) {
        printf("usage: %s <image> <fat16|fat32> [lfn]\n", argv[0]);
        return 2;
    }
    g_image_path = argv[1];
    want_type = argv[2];
    want_lfn = (argc > 3 && strcmp(argv[3], "lfn") == 0);

    if (load_image(g_image_path) != 0) {
        return 1;
    }

    memset(&blk, 0, sizeof(blk));
    blk.loaded_lba = FAT_BLOCK_NO_LBA;
    fat_open_pool_init(&pool);
    fat_mount_init(&mnt, 0u);
    rc = fat_geom_mount_step(&mnt, &blk);
    CHECK(rc == FAT_R_DONE, "the formatter's volume mounts");
    if (rc != FAT_R_DONE) {
        return 1;
    }
    CHECK(fat_mount_ready(&mnt), "mount reports ready");

    if (strcmp(want_type, "fat32") == 0) {
        CHECK(mnt.fat_type == FAT_TYPE_32, "detected as FAT32");
        CHECK(mnt.root_cluster >= 2u, "FAT32 root cluster is usable");
    } else {
        CHECK(mnt.fat_type == FAT_TYPE_16, "detected as FAT16");
        CHECK(mnt.root_entry_count > 0u, "FAT16 has a fixed root region");
    }
    /* A real formatter writes two FAT copies; the write path has to keep both
     * in step, which fsck checks after this runs. */
    CHECK(mnt.fat_count >= 1u, "FAT copy count parsed");

    /* --- READ what the formatter wrote. --- */
    CHECK(resolve_ok(&blk, &mnt, "/README.TXT", &info), "/README.TXT resolves");
    CHECK(info.size == 20u, "/README.TXT has the size the host wrote");
    CHECK(resolve_ok(&blk, &mnt, "/SUBDIR/CHILD.TXT", &info), "/SUBDIR/CHILD.TXT resolves");
    CHECK(resolve_ok(&blk, &mnt, "/SIZED.BIN", &info), "/SIZED.BIN resolves");
    CHECK(info.size == 64u, "/SIZED.BIN is 64 bytes");

    /* MANYFILES/ spans several clusters at these cluster sizes, so its last
     * entries are only reachable through the chain-walking scan -- against a
     * real formatter's allocation rather than one this repository chose. */
    CHECK(resolve_ok(&blk, &mnt, "/MANYFILES/F00.TXT", &info), "first entry of a big directory");
    CHECK(resolve_ok(&blk, &mnt, "/MANYFILES/F63.TXT", &info), "LAST entry of a big directory");

    if (want_lfn) {
        CHECK(resolve_ok(&blk, &mnt, "/a-long-file-name.txt", &info), "a long file name resolves");
        CHECK(resolve_ok(&blk, &mnt, "/Mixed Case Name.txt", &info),
              "a long name with spaces and case resolves");
    }

    /* Listing the root must reach the formatter's entries. */
    memset(&op, 0, sizeof(op));
    op.source = 7;
    op.owner = 7;
    op.request_id = 1;
    op.readdir.listing = (fs_listing_t){1, (uint32_t)XFER_CAP, 0u, 0u, 0u, 0u, 0u, WASMOS_ERR_NONE};
    rc = fat_op_readdir(&op, &blk, &mnt);
    const uint32_t listed =
        op.readdir.listing.bytes < STREAM_CAP - 1u ? op.readdir.listing.bytes : STREAM_CAP - 1u;
    memcpy(g_stream, g_xfer, listed);
    g_stream[listed] = '\0';
    CHECK(rc == FAT_R_DONE, "readdir of the root completes");
    CHECK(strstr(g_stream, "README.TXT") != NULL, "listing includes README.TXT");
    CHECK(strstr(g_stream, "SUBDIR") != NULL, "listing includes SUBDIR");

    /* --- MODIFY, for the external tools to judge. --- */

    /* (a) A new, empty file. */
    memset(&create, 0, sizeof(create));
    create.path = "/WROTE.TXT";
    create.source = -1;
    rc = fat_create_empty_file(&create, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "creating a file succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/WROTE.TXT", &info), "the created file resolves back");
    CHECK(info.size == 0u, "a new file starts empty");

    /* (b) A new file WITH CONTENT, small enough to stay inside one sector. */
    memset(&create, 0, sizeof(create));
    create.path = "/HELLO.TXT";
    create.source = -1;
    rc = fat_create_empty_file(&create, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "creating the content file succeeds");
    CHECK(write_file_content(&blk,
                             &mnt,
                             &pool,
                             "/HELLO.TXT",
                             (const uint8_t*)HELLO_TEXT,
                             (uint32_t)strlen(HELLO_TEXT)) == 0,
          "writing content succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/HELLO.TXT", &info), "the content file resolves back");
    CHECK(info.size == (uint32_t)strlen(HELLO_TEXT), "its recorded size is the byte count");
    CHECK(info.cluster >= 2u, "it owns a real first cluster");
    memset(readback, 0, sizeof(readback));
    CHECK(read_file_content(&blk, &mnt, "/HELLO.TXT", readback, (uint32_t)strlen(HELLO_TEXT)) == 0,
          "reading the content back succeeds");
    CHECK(memcmp(readback, HELLO_TEXT, strlen(HELLO_TEXT)) == 0,
          "the driver reads back exactly what it wrote");

    /* (c) A file spanning several clusters, so the chain is walked on write and
     *     on read rather than everything landing in one. */
    memset(&create, 0, sizeof(create));
    create.path = "/BIG.BIN";
    create.source = -1;
    rc = fat_create_empty_file(&create, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "creating the multi-cluster file succeeds");
    for (i = 0; i < BIG_LEN; ++i) {
        big[i] = (uint8_t)(i * 7u + 3u); /* position-dependent: a shifted copy fails */
    }
    CHECK(write_file_content(&blk, &mnt, &pool, "/BIG.BIN", big, BIG_LEN) == 0,
          "writing a multi-cluster file succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/BIG.BIN", &info), "the multi-cluster file resolves back");
    CHECK(info.size == BIG_LEN, "its size spans more than one cluster");
    memset(bigback, 0, sizeof(bigback));
    CHECK(read_file_content(&blk, &mnt, "/BIG.BIN", bigback, BIG_LEN) == 0,
          "reading the multi-cluster file back succeeds");
    CHECK(memcmp(bigback, big, BIG_LEN) == 0, "every byte survives the chain walk");

    /* And through fat_op_read itself, which is the path a client actually uses:
     * whole sectors go straight to the client buffer, partial ones bounce
     * through the staging sector. BIG_LEN is deliberately not a sector multiple
     * so both halves run. */
    memset(bigback, 0, sizeof(bigback));
    CHECK(read_via_op(&blk, &mnt, &pool, "/BIG.BIN", bigback, BIG_LEN) == 0,
          "reading it back through fat_op_read succeeds");
    CHECK(memcmp(bigback, big, BIG_LEN) == 0, "fat_op_read returns every byte intact");
    memset(readback, 0, sizeof(readback));
    CHECK(read_via_op(&blk, &mnt, &pool, "/HELLO.TXT", readback, (uint32_t)strlen(HELLO_TEXT)) == 0,
          "a sub-sector read through fat_op_read succeeds");
    CHECK(memcmp(readback, HELLO_TEXT, strlen(HELLO_TEXT)) == 0,
          "and returns exactly the written content");

    /* (d) OVERWRITE an existing file the formatter wrote.
     *
     * A write is not a truncate: fat_op_write only ever GROWS the recorded
     * size, so writing 19 bytes over this 20-byte file replaces the first 19
     * and leaves the 20th in place. Shrinking is what O_TRUNC does at open
     * time. The external check compares all 20 bytes, retained tail included,
     * which is the only way to tell a correct partial overwrite from a
     * truncation that silently lost a byte. */
    CHECK(resolve_ok(&blk, &mnt, "/README.TXT", &info), "the formatter's file is there to modify");
    CHECK(info.size == 20u, "it starts at the size the formatter wrote");
    CHECK(write_file_content(&blk,
                             &mnt,
                             &pool,
                             "/README.TXT",
                             (const uint8_t*)MODIFIED_TEXT,
                             (uint32_t)strlen(MODIFIED_TEXT)) == 0,
          "overwriting an existing file succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/README.TXT", &info), "it still resolves after modification");
    CHECK(info.size == 20u, "a shorter write does not shrink the file");
    memset(readback, 0, sizeof(readback));
    CHECK(read_file_content(&blk, &mnt, "/README.TXT", readback, 20u) == 0,
          "reading the modified file back succeeds");
    CHECK(memcmp(readback, MODIFIED_TEXT, strlen(MODIFIED_TEXT)) == 0,
          "the overwritten prefix is what was written");
    CHECK(readback[19] == '\n', "the byte past the write is the formatter's, retained");

    /* (d2) A TRUNCATING overwrite, through the real open path.
     *
     * This is the case fat_op_write alone cannot express: O_TRUNC is handled by
     * fat_op_open, so a slot built by hand never reaches it. The formatter left
     * 64 bytes here; opening with O_TRUNC must reset the size to 0 before the
     * 19-byte write, leaving a 19-byte file rather than 19 new bytes in front of
     * 45 stale ones. The external check compares the whole file, which is what
     * distinguishes those two outcomes. */
    trunc_fd = open_via_op(&blk, &mnt, &pool, "/TRUNCME.TXT", 1 /* write */ | FAT_OPEN_TRUNC);
    CHECK(trunc_fd >= 0, "opening with O_TRUNC succeeds");
    if (trunc_fd >= 0) {
        CHECK(resolve_ok(&blk, &mnt, "/TRUNCME.TXT", &info), "the truncated file still resolves");
        CHECK(info.size == 0u, "O_TRUNC resets the recorded size at open time");
        CHECK(write_fd_content(&blk,
                               &mnt,
                               &pool,
                               trunc_fd,
                               (const uint8_t*)MODIFIED_TEXT,
                               (uint32_t)strlen(MODIFIED_TEXT)) == 0,
              "writing the shorter payload succeeds");
        CHECK(resolve_ok(&blk, &mnt, "/TRUNCME.TXT", &info), "it resolves after the write");
        CHECK(info.size == (uint32_t)strlen(MODIFIED_TEXT),
              "the file is now exactly the new content's length");
        memset(readback, 0, sizeof(readback));
        CHECK(read_file_content(
                  &blk, &mnt, "/TRUNCME.TXT", readback, (uint32_t)strlen(MODIFIED_TEXT)) == 0,
              "reading the truncated file back succeeds");
        CHECK(memcmp(readback, MODIFIED_TEXT, strlen(MODIFIED_TEXT)) == 0,
              "and its content is the new payload");
    }

    /* (e) A directory, and a file inside it. */
    memset(&mkdir_ctx, 0, sizeof(mkdir_ctx));
    mkdir_ctx.path = "/MADEDIR";
    mkdir_ctx.source = -1;
    rc = fat_create_directory(&mkdir_ctx, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "mkdir succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/MADEDIR", &info), "the created directory resolves back");
    CHECK((info.attr & 0x10) != 0, "it is marked a directory");

    memset(&create, 0, sizeof(create));
    create.path = "/MADEDIR/INNER.TXT";
    create.source = -1;
    rc = fat_create_empty_file(&create, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "creating a file inside it succeeds");
    CHECK(write_file_content(&blk,
                             &mnt,
                             &pool,
                             "/MADEDIR/INNER.TXT",
                             (const uint8_t*)INNER_TEXT,
                             (uint32_t)strlen(INNER_TEXT)) == 0,
          "writing content inside the new directory succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/MADEDIR/INNER.TXT", &info), "the nested file resolves back");
    CHECK(info.size == (uint32_t)strlen(INNER_TEXT), "the nested file has its content size");

    /* (e4) A long name that GROWS a directory. The driver lays EDGEDIR/ out
     *      itself, so the edge is exact: in a one-sector cluster (16 entries),
     *      ".", ".." and twelve short names leave two free slots, and a name
     *      needing three entries starts in them and grows the directory into a
     *      new cluster. Each file gets content, so the external check sees the
     *      grown directory, the data chains and every name it holds.
     *      Regression: #676 */
    if (mnt.sectors_per_cluster == 1u && mnt.bytes_per_sector == 512u) {
        static char edge_path[32];
        static char edge_text[16];

        memset(&mkdir_ctx, 0, sizeof(mkdir_ctx));
        mkdir_ctx.path = "/EDGEDIR";
        mkdir_ctx.source = -1;
        CHECK(fat_create_directory(&mkdir_ctx, &blk, &mnt) == FAT_R_DONE, "EDGEDIR is created");
        for (i = 1; i <= 12u; ++i) {
            snprintf(edge_path, sizeof(edge_path), "/EDGEDIR/E%02u.TXT", (unsigned)i);
            snprintf(edge_text, sizeof(edge_text), "edge %02u\n", (unsigned)i);
            memset(&create, 0, sizeof(create));
            create.path = edge_path;
            create.source = -1;
            CHECK(fat_create_empty_file(&create, &blk, &mnt) == FAT_R_DONE,
                  "a short name fills EDGEDIR's first cluster");
            CHECK(write_file_content(&blk,
                                     &mnt,
                                     &pool,
                                     edge_path,
                                     (const uint8_t*)edge_text,
                                     (uint32_t)strlen(edge_text)) == 0,
                  "and gets its content");
        }
        memset(&create, 0, sizeof(create));
        create.path = "/EDGEDIR/edge-long-name.txt";
        create.source = -1;
        rc = fat_create_empty_file(&create, &blk, &mnt);
        CHECK(rc == FAT_R_DONE, "creating a long name that grows the directory succeeds");
        CHECK(write_file_content(&blk,
                                 &mnt,
                                 &pool,
                                 "/EDGEDIR/edge-long-name.txt",
                                 (const uint8_t*)INNER_TEXT,
                                 (uint32_t)strlen(INNER_TEXT)) == 0,
              "writing into the file in the grown directory succeeds");
        CHECK(resolve_ok(&blk, &mnt, "/EDGEDIR/edge-long-name.txt", &info),
              "the long name resolves in the grown directory");
        CHECK(info.size == (uint32_t)strlen(INNER_TEXT), "it has its content size");
        CHECK(resolve_ok(&blk, &mnt, "/EDGEDIR/E12.TXT", &info),
              "the directory's last short name still resolves");
    }

    /* (e2) RENAME a file the formatter wrote, and MOVE another into a
     *      directory. The chain is never copied, so the host must see the same
     *      bytes under the new name -- that is the whole contract. */
    CHECK(resolve_ok(&blk, &mnt, "/SUBDIR/CHILD.TXT", &info), "the rename source exists");
    rename_cluster = info.cluster;
    rename_size = info.size;
    memset(&rename_ctx, 0, sizeof(rename_ctx));
    rename_ctx.old_path = "/SUBDIR/CHILD.TXT";
    rename_ctx.new_path = "/SUBDIR/RENAMED.TXT";
    rename_ctx.source = -1;
    rc = fat_rename_path(&rename_ctx, &blk, &mnt, NULL, 0);
    CHECK(rc == FAT_R_DONE, "renaming within a directory succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/SUBDIR/RENAMED.TXT", &info), "the new name resolves");
    CHECK(info.cluster == rename_cluster, "the rename did not relocate the data");
    CHECK(info.size == rename_size, "the size came through unchanged");
    CHECK(!resolve_ok(&blk, &mnt, "/SUBDIR/CHILD.TXT", &info), "the old name is gone");

    memset(&rename_ctx, 0, sizeof(rename_ctx));
    rename_ctx.old_path = "/HELLO.TXT";
    rename_ctx.new_path = "/MADEDIR/MOVED.TXT";
    rename_ctx.source = -1;
    rc = fat_rename_path(&rename_ctx, &blk, &mnt, NULL, 0);
    CHECK(rc == FAT_R_DONE, "moving into another directory succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/MADEDIR/MOVED.TXT", &info), "it resolves under the new parent");
    CHECK(!resolve_ok(&blk, &mnt, "/HELLO.TXT", &info), "and is gone from the old one");

    /* (e3) Create inside a directory the FORMATTER made multi-cluster.
     *      MANYFILES/ holds 64 entries at one sector per cluster, so its first
     *      cluster is long full -- this is the case that failed NO_SPACE until
     *      directory slots were addressed across the chain. fsck then judges
     *      whether the slot (or the appended cluster) is structurally sound. */
    memset(&create, 0, sizeof(create));
    create.path = "/MANYFILES/ADDED.TXT";
    create.source = -1;
    rc = fat_create_empty_file(&create, &blk, &mnt);
    CHECK(rc == FAT_R_DONE, "creating in a multi-cluster directory succeeds");
    CHECK(write_file_content(&blk,
                             &mnt,
                             &pool,
                             "/MANYFILES/ADDED.TXT",
                             (const uint8_t*)INNER_TEXT,
                             (uint32_t)strlen(INNER_TEXT)) == 0,
          "writing its content succeeds");
    CHECK(resolve_ok(&blk, &mnt, "/MANYFILES/ADDED.TXT", &info), "the new entry resolves");
    /* The formatter's own entries in that directory must be untouched -- a slot
     * search that mis-resolved an index would overwrite one of them. */
    CHECK(resolve_ok(&blk, &mnt, "/MANYFILES/F00.TXT", &info), "its first entry survives");
    CHECK(resolve_ok(&blk, &mnt, "/MANYFILES/F63.TXT", &info), "its last entry survives");

    /* (f) DELETE one of the formatter's files. */
    memset(&remove_ctx, 0, sizeof(remove_ctx));
    remove_ctx.path = "/SIZED.BIN";
    remove_ctx.source = -1;
    remove_ctx.is_rmdir = 0;
    rc = fat_remove_path(&remove_ctx, &blk, &mnt, NULL, 0);
    CHECK(rc == FAT_R_DONE, "unlinking one of the formatter's files succeeds");
    CHECK(!resolve_ok(&blk, &mnt, "/SIZED.BIN", &info), "the unlinked file no longer resolves");
    CHECK(resolve_ok(&blk, &mnt, "/SUBDIR/RENAMED.TXT", &info), "an unrelated file survives it");

    if (store_image(g_image_path) != 0) {
        return 1;
    }

    if (g_failures) {
        printf("test_fat_image %s: %d failure(s)\n", g_image_path, g_failures);
        return 1;
    }
    printf("test_fat_image %s: ok\n", g_image_path);
    return 0;
}
