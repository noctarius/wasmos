/* Host unit test for the mkfs_wfs command line (src/tools/mkfs_wfs/main.c).
 *
 * test_wfs_mkfs and test_wfs_populate drive the formatter with in-memory
 * entries; this suite runs the tool itself — argument parsing, the --populate
 * tree walk, the host-file read callback and the image sink — over a real
 * directory, and checks the image it writes.
 *
 * main.c is compiled into this translation unit with its `main` renamed, so the
 * cases call the tool exactly as the build's MKFS step does and can inspect the
 * plan it formatted from (g_entries, g_names, g_plan, g_count are main.c's).
 */
#define _DEFAULT_SOURCE /* glibc: POSIX and BSD declarations under -std=c11 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#define main mkfs_wfs_main
#include "../../src/tools/mkfs_wfs/main.c"
#undef main

#include "test_shuffle.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

#define TEST_UUID "2c6f9108e34a477da95138bd120ce566"
#define TEST_BS 4096u
#define TEST_VOL "16M"

/* Deterministic content, distinct per seed at every offset: 31 is odd, so
 * seed * 31 differs modulo 256 for every seed below 256. */
static uint8_t content_byte(uint32_t seed, uint64_t offset) {
    return (uint8_t)((seed * 31u + (uint32_t)(offset * 7u) + (uint32_t)(offset >> 8)) & 0xFFu);
}

static int write_content(const char* path, uint32_t seed, uint32_t size) {
    FILE* f = fopen(path, "wb");
    uint32_t i;

    if (!f) {
        return -1;
    }
    for (i = 0; i < size; ++i) {
        if (fputc(content_byte(seed, i), f) == EOF) {
            fclose(f);
            return -1;
        }
    }
    return fclose(f) == 0 ? 0 : -1;
}

static int matches(const uint8_t* got, uint32_t seed, uint64_t offset, uint32_t len) {
    uint32_t i;

    for (i = 0; i < len; ++i) {
        if (got[i] != content_byte(seed, offset + i)) {
            return 0;
        }
    }
    return 1;
}

/* A scratch directory under $TMPDIR (or /tmp), filled with `count` files named
 * fNN, each `size` bytes of content seeded by NN. */
typedef struct {
    char root[512];
    char tree[600];
    char image[600];
    uint32_t count;
} scratch_t;

static int scratch_create(scratch_t* s, uint32_t count, uint32_t size) {
    const char* tmp = getenv("TMPDIR");
    uint32_t i;

    memset(s, 0, sizeof(*s));
    snprintf(s->root, sizeof(s->root), "%s/mkfs_wfs_cli_XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(s->root)) {
        return -1;
    }
    snprintf(s->tree, sizeof(s->tree), "%s/tree", s->root);
    snprintf(s->image, sizeof(s->image), "%s/vol.img", s->root);
    if (mkdir(s->tree, 0755) != 0) {
        return -1;
    }
    for (i = 0; i < count; ++i) {
        char path[700];

        snprintf(path, sizeof(path), "%s/f%02u", s->tree, i);
        if (write_content(path, i, size) != 0) {
            return -1;
        }
        s->count = i + 1u;
    }
    return 0;
}

static void scratch_remove(scratch_t* s) {
    uint32_t i;

    for (i = 0; i < s->count; ++i) {
        char path[700];

        snprintf(path, sizeof(path), "%s/f%02u", s->tree, i);
        unlink(path);
    }
    unlink(s->image);
    rmdir(s->tree);
    rmdir(s->root);
}

static uint8_t* read_whole(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb");
    uint8_t* buf;
    long len = 0;

    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) == 0) {
        len = ftell(f);
    }
    if (len <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (uint8_t*)malloc((size_t)len);
    if (buf && fread(buf, 1u, (size_t)len, f) != (size_t)len) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *out_len = (size_t)len;
    return buf;
}

/* ---- cases --------------------------------------------------------------- */

#define FD_LIMIT 32u
#define TREE_FILES 64u
#define FILE_SIZE (TEST_BS + 904u) /* two data blocks: never inline */

/* Regression: #1273 -- --populate opened each source file on its first read and
 * closed them all only after the format, so a tree with more files than
 * RLIMIT_NOFILE failed with EMFILE, reported as "cannot read <path>" followed by
 * "block-device I/O error". The build formats wasmos.img from a ~280-file tree,
 * which failed under macOS's default `ulimit -n 256`. Here the tree holds twice
 * as many files as the descriptor limit allows open. */
static void test_a_tree_larger_than_the_descriptor_limit_populates(void) {
    scratch_t s;
    char* argv[11];
    struct rlimit saved;
    struct rlimit lowered;
    uint8_t* img = NULL;
    size_t img_len = 0;
    uint32_t found = 0;
    uint32_t i;
    int rc;

    if (scratch_create(&s, TREE_FILES, FILE_SIZE) != 0) {
        expect(0, "the scratch tree is created");
        scratch_remove(&s);
        return;
    }
    if (getrlimit(RLIMIT_NOFILE, &saved) != 0) {
        expect(0, "getrlimit");
        scratch_remove(&s);
        return;
    }
    lowered = saved;
    if (lowered.rlim_cur == RLIM_INFINITY || lowered.rlim_cur > FD_LIMIT) {
        lowered.rlim_cur = FD_LIMIT;
    }
    if (setrlimit(RLIMIT_NOFILE, &lowered) != 0) {
        expect(0, "setrlimit lowers the descriptor limit");
        scratch_remove(&s);
        return;
    }
    argv[0] = "mkfs_wfs";
    argv[1] = "--quiet";
    argv[2] = "--block-size";
    argv[3] = "4096";
    argv[4] = "--uuid";
    argv[5] = TEST_UUID;
    argv[6] = "--populate";
    argv[7] = s.tree;
    argv[8] = s.image;
    argv[9] = TEST_VOL;
    argv[10] = NULL;
    rc = mkfs_wfs_main(10, argv);
    expect(setrlimit(RLIMIT_NOFILE, &saved) == 0, "the descriptor limit is restored");

    expect(rc == 0, "mkfs_wfs --populate succeeds with more files than descriptors");
    expect(g_count == TREE_FILES, "every file in the tree became an entry");

    img = read_whole(s.image, &img_len);
    expect(img != NULL, "the image reads back");
    for (i = 0; img && i < g_count; ++i) {
        char* end = NULL;
        unsigned long idx = g_names[i][0] == 'f' ? strtoul(g_names[i] + 1, &end, 10) : TREE_FILES;
        uint64_t at = (uint64_t)g_plan[i].first_block * TEST_BS;

        if (!end || *end != '\0' || idx >= TREE_FILES) {
            continue;
        }
        if (g_plan[i].inline_data || g_plan[i].block_count != 2u || g_plan[i].first_block == 0u ||
            at + FILE_SIZE > img_len) {
            continue;
        }
        if (matches(img + at, (uint32_t)idx, 0u, FILE_SIZE)) {
            found++;
        }
    }
    expect(found == TREE_FILES, "every file's content is in the image at its planned blocks");
    if (found != TREE_FILES) {
        printf(
            "  %u of %u files found in the image (mkfs_wfs returned %d)\n", found, TREE_FILES, rc);
    }

    free(img);
    scratch_remove(&s);
}

/* The volume the sparse case formats. Larger than TEST_VOL: APFS stores a file
 * of 16 MiB written with gaps fully allocated, while at 32 MiB it keeps the
 * gaps as holes. */
#define SPARSE_VOL "32M"
#define SPARSE_BYTES (32u * 1024u * 1024u)

/* Format the scratch tree into a SPARSE_VOL `image` with the pinned uuid,
 * adding --sparse when `sparse` is set. main.c's entry table accumulates across
 * calls, so it is emptied first. */
static int format_tree(const scratch_t* s, const char* image, int sparse) {
    char* argv[12];
    int n = 0;

    g_count = 0;
    g_skipped = 0;
    argv[n++] = "mkfs_wfs";
    argv[n++] = "--quiet";
    if (sparse) {
        argv[n++] = "--sparse";
    }
    argv[n++] = "--uuid";
    argv[n++] = TEST_UUID;
    argv[n++] = "--populate";
    argv[n++] = (char*)s->tree;
    argv[n++] = (char*)image;
    argv[n++] = SPARSE_VOL;
    argv[n] = NULL;
    return mkfs_wfs_main(n, argv);
}

/* Whether the filesystem under `dir` keeps the gaps of a SPARSE_BYTES file as
 * holes when it is written the way a sparse image is: one block at the start,
 * one further in, then extended by ftruncate. Where it does not, a sparse image
 * is as large on disk as a dense one and only the content half of the --sparse
 * contract is observable. */
static int holes_supported(const char* dir) {
    static uint8_t block[TEST_BS];
    char path[600];
    struct stat st;
    FILE* f;
    int ok = 0;

    snprintf(path, sizeof(path), "%s/hole-probe", dir);
    f = fopen(path, "wb");
    if (!f) {
        return 0;
    }
    memset(block, 0xA5, sizeof(block));
    if (fwrite(block, 1u, sizeof(block), f) == sizeof(block) &&
        fseeko(f, (off_t)(SPARSE_BYTES / 2u), SEEK_SET) == 0 &&
        fwrite(block, 1u, sizeof(block), f) == sizeof(block) && fflush(f) == 0 &&
        ftruncate(fileno(f), (off_t)SPARSE_BYTES) == 0 && fstat(fileno(f), &st) == 0) {
        ok = (uint64_t)st.st_blocks * 512u < (uint64_t)st.st_size / 2u;
    }
    fclose(f);
    unlink(path);
    return ok;
}

/* --sparse changes where the image's bytes are stored, never what they are: the
 * image is byte-for-byte the one written without it, at the same length, even
 * when the file it replaces held other data at the offsets left as holes. On a
 * filesystem with holes it allocates less than half of the volume, which is
 * nearly all free space. */
static void test_a_sparse_image_matches_the_dense_one_and_allocates_less(void) {
    scratch_t s;
    char sparse_path[700];
    static uint8_t ones[TEST_BS];
    uint8_t* dense = NULL;
    uint8_t* sparse = NULL;
    size_t dense_len = 0;
    size_t sparse_len = 0;
    struct stat dst;
    struct stat sst;
    FILE* junk;
    uint32_t i;

    if (scratch_create(&s, 3u, FILE_SIZE) != 0) {
        expect(0, "the scratch tree is created");
        scratch_remove(&s);
        return;
    }
    snprintf(sparse_path, sizeof(sparse_path), "%s/sparse.img", s.root);

    /* A previous image at the sparse path, all 0xFF and as long as the volume. */
    memset(ones, 0xFF, sizeof(ones));
    junk = fopen(sparse_path, "wb");
    for (i = 0; junk && i < SPARSE_BYTES / TEST_BS; ++i) {
        fwrite(ones, 1u, sizeof(ones), junk);
    }
    expect(junk != NULL && fclose(junk) == 0, "the stale image is written");

    expect(format_tree(&s, s.image, 0) == 0, "mkfs_wfs formats the dense image");
    expect(format_tree(&s, sparse_path, 1) == 0, "mkfs_wfs --sparse formats the sparse image");

    dense = read_whole(s.image, &dense_len);
    sparse = read_whole(sparse_path, &sparse_len);
    expect(dense != NULL && sparse != NULL, "both images read back");
    expect(dense_len == SPARSE_BYTES, "the dense image is the volume's size");
    expect(sparse_len == dense_len, "the sparse image has the dense image's length");
    expect(dense && sparse && sparse_len == dense_len && memcmp(dense, sparse, dense_len) == 0,
           "the sparse image is byte-identical to the dense one");

    if (holes_supported(s.root)) {
        expect(stat(s.image, &dst) == 0 && stat(sparse_path, &sst) == 0, "both images stat");
        expect((uint64_t)sst.st_blocks * 512u < (uint64_t)sst.st_size / 2u,
               "the sparse image allocates less than half its length");
        expect(sst.st_blocks < dst.st_blocks, "the sparse image allocates less than the dense one");
    } else {
        printf("  [skip] %s stores no holes; allocation not checked\n", s.root);
    }

    free(dense);
    free(sparse);
    unlink(sparse_path);
    scratch_remove(&s);
    g_count = 0;
}

/* The formatter's block function is pure and may be asked for any block in any
 * order (wfs_mkfs.h), so the read callback cannot assume one source is
 * finished before the next begins. Reads that alternate between two sources
 * each return their own source's bytes. */
static void test_reads_alternating_between_sources_return_each_ones_bytes(void) {
    static source_t a;
    static source_t b;
    static uint8_t buf[TEST_BS];
    scratch_t s;
    int ok = 1;

    if (scratch_create(&s, 2u, 2u * TEST_BS) != 0) {
        expect(0, "the scratch tree is created");
        scratch_remove(&s);
        return;
    }
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    snprintf(a.path, sizeof(a.path), "%s/f00", s.tree);
    snprintf(b.path, sizeof(b.path), "%s/f01", s.tree);

    ok &= source_read(&a, 0u, buf, TEST_BS) == 0 && matches(buf, 0u, 0u, TEST_BS);
    ok &= source_read(&b, TEST_BS, buf, TEST_BS) == 0 && matches(buf, 1u, TEST_BS, TEST_BS);
    ok &= source_read(&a, TEST_BS, buf, TEST_BS) == 0 && matches(buf, 0u, TEST_BS, TEST_BS);
    ok &= source_read(&b, 0u, buf, TEST_BS) == 0 && matches(buf, 1u, 0u, TEST_BS);
    expect(ok, "alternating reads return each source's own bytes");

    scratch_remove(&s);
}

static const wasmos_test_void_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_a_tree_larger_than_the_descriptor_limit_populates),
    WASMOS_TEST_CASE(test_reads_alternating_between_sources_return_each_ones_bytes),
    WASMOS_TEST_CASE(test_a_sparse_image_matches_the_dense_one_and_allocates_less),
};

int main(void) {
    uint64_t seed = wasmos_test_run_all_void(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));

    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_mkfs_wfs_cli: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_mkfs_wfs_cli: %d checks passed\n", g_checks);
    return 0;
}
