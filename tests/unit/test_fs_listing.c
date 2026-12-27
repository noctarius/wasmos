/* Host unit test for a filesystem backend's side of FS_IPC_READDIR_REQ
 * (src/drivers/include/wasmos/fs_listing.h).
 *
 * A listing goes into the client's buffer one line per entry -- the name, a
 * '/' for a directory, a '\n' -- whole lines only. A directory that does not
 * fit is listed in chunks: each reply names the cursor to continue from, and
 * the chunks put together are the whole listing, each entry once. An entry
 * whose line cannot fit an empty chunk fails the listing instead of stalling
 * it, and a name too long for a line is refused. A request is served only
 * when its descriptor is well formed and the client's buffer was lent by the
 * requester with WRITE. On a completion channel the listing goes into the
 * request's result target instead: a range of a buffer that starts at an
 * offset, or the inline bytes the completion carries.
 *
 * Regression: #406 -- a listing used to be streamed four bytes per message,
 * and a large directory filled the client's endpoint: the messages that met it
 * full were dropped and the client waited for the rest forever. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/fs_listing.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* ---- transfer buffers ------------------------------------------------------ */

#define REQ_BUFFER 3
#define OUT_BUFFER 4
#define FSMGR 9
#define OTHER 10

static uint8_t g_req[512];
static uint8_t g_out[512];
static uint32_t g_out_lender;
static uint32_t g_out_rights;

int32_t wasmos_xfer_buffer_read(int32_t buffer, void* dst, int32_t len, int32_t offset) {
    if (buffer != REQ_BUFFER || offset < 0 || len < 0 ||
        (uint32_t)offset + (uint32_t)len > sizeof(g_req)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    memcpy(dst, g_req + offset, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer, const void* src, int32_t len, int32_t offset) {
    if (buffer != OUT_BUFFER || offset < 0 || len < 0 ||
        (uint32_t)offset + (uint32_t)len > sizeof(g_out)) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    memcpy(g_out + offset, src, (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_lent_by(int32_t buffer, int32_t lender, int32_t flags) {
    if (buffer != OUT_BUFFER) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if ((uint32_t)lender != g_out_lender) {
        return WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    }
    return ((g_out_rights & (uint32_t)flags) == (uint32_t)flags)
               ? 0
               : WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
}

/* A request for `path` with `cap` bytes from `cursor`, lent WRITE by
 * fs-manager. Returns its size. */
static int32_t put_request(const char* path, uint32_t cap, uint32_t cursor) {
    wasmos_fs_readdir_desc_t d;
    memset(&d, 0, sizeof(d));
    d.version = FS_READDIR_DESC_VERSION;
    d.path_len = (uint32_t)strlen(path);
    d.out_buffer_id = OUT_BUFFER;
    d.out_cap = cap;
    d.cursor = cursor;
    memset(g_req, 0, sizeof(g_req));
    memcpy(g_req, &d, sizeof(d));
    memcpy(g_req + sizeof(d), path, d.path_len);
    memset(g_out, 0, sizeof(g_out));
    g_out_lender = FSMGR;
    g_out_rights = WASMOS_BUFFER_GRANT_WRITE;
    return (int32_t)(sizeof(d) + d.path_len);
}

/* ---- a directory ----------------------------------------------------------- */

typedef struct {
    const char* name;
    int is_dir;
} entry_t;

static const entry_t k_dir[] = {
    {"apps", 1},
    {"readme.txt", 0},
    {"calculator.wap", 0},
    {"system", 1},
    {"hello_zig.wap", 0},
};
#define DIR_COUNT ((int)(sizeof(k_dir) / sizeof(k_dir[0])))
static const char k_listing[] = "apps/\nreadme.txt\ncalculator.wap\nsystem/\nhello_zig.wap\n";

/* List k_dir as a backend would: offer entries in order until told to stop. */
static void walk(fs_listing_t* l) {
    for (int i = 0; i < DIR_COUNT; ++i) {
        if (!fs_listing_add(l, k_dir[i].name, (uint32_t)strlen(k_dir[i].name), k_dir[i].is_dir)) {
            break;
        }
    }
}

static int32_t begin(fs_listing_t* l, int32_t size, char* path, uint32_t* path_len) {
    return fs_listing_begin(l, REQ_BUFFER, size, FSMGR, path, 64u, path_len);
}

/* ---- cases ----------------------------------------------------------------- */

static void test_a_listing_that_fits_is_one_chunk(void) {
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    const int32_t size = put_request("boot/apps", 256u, 0u);
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_NONE, "the request is accepted");
    CHECK(path_len == 9u && strcmp(path, "boot/apps") == 0, "the path follows the descriptor");
    walk(&l);
    int32_t bytes = 0, entries = 0, next = -1;
    CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE, "it succeeds");
    fs_listing_reply(&l, &bytes, &entries, &next);
    CHECK(bytes == (int32_t)strlen(k_listing) && entries == DIR_COUNT, "every entry is written");
    CHECK(next == 0, "and the listing is complete");
    CHECK(memcmp(g_out, k_listing, strlen(k_listing)) == 0,
          "one line per entry, directories marked with '/'");
}

static void test_chunks_put_together_are_the_whole_listing(void) {
    for (uint32_t cap = 15u; cap <= 60u; ++cap) {
        char got[256] = {0};
        uint32_t got_len = 0;
        uint32_t cursor = 0;
        int rounds = 0;
        for (;;) {
            fs_listing_t l;
            char path[64];
            uint32_t path_len = 0;
            const int32_t size = put_request("/", cap, cursor);
            CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_NONE, "a chunk is accepted");
            walk(&l);
            int32_t bytes = 0, entries = 0, next = 0;
            CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE, "a chunk succeeds");
            fs_listing_reply(&l, &bytes, &entries, &next);
            CHECK((uint32_t)bytes <= cap && entries > 0,
                  "a chunk holds whole lines within its cap");
            CHECK(bytes == 0 || g_out[bytes - 1] == '\n', "and ends at a line's end");
            memcpy(got + got_len, g_out, (size_t)bytes);
            got_len += (uint32_t)bytes;
            if (next == 0 || ++rounds > DIR_COUNT) {
                break;
            }
            CHECK((uint32_t)next > cursor, "the cursor advances");
            cursor = (uint32_t)next;
        }
        CHECK(got_len == strlen(k_listing) && memcmp(got, k_listing, got_len) == 0,
              "the chunks are the whole listing, each entry once");
    }
}

static void test_a_cursor_past_the_end_is_an_empty_complete_chunk(void) {
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    const int32_t size = put_request("/", 256u, 99u);
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_NONE, "accepted");
    walk(&l);
    int32_t bytes = -1, entries = -1, next = -1;
    fs_listing_reply(&l, &bytes, &entries, &next);
    CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE && bytes == 0 && entries == 0 && next == 0,
          "nothing more to list");
}

static void test_an_entry_that_cannot_fit_fails_the_listing(void) {
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    const int32_t size = put_request("/", 4u, 0u);
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_NONE, "accepted");
    walk(&l);
    CHECK(fs_listing_status(&l) == WASMOS_ERR_FS_SPAN_TOO_SMALL,
          "a buffer smaller than one line cannot advance, and says so");
}

static void test_a_name_too_long_for_a_line_is_refused(void) {
    char name[FS_LISTING_NAME_MAX + 2u];
    memset(name, 'x', sizeof(name));
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    const int32_t size = put_request("/", 400u, 0u);
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_NONE, "accepted");
    CHECK(fs_listing_add(&l, name, FS_LISTING_NAME_MAX, 0) == 1, "the longest name fits");
    CHECK(fs_listing_add(&l, name, FS_LISTING_NAME_MAX + 1u, 0) == 0 &&
              fs_listing_status(&l) == WASMOS_ERR_FS_NAME,
          "a longer one is refused");
}

static void test_a_malformed_request_is_refused(void) {
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    int32_t size = put_request("boot", 256u, 0u);
    CHECK(begin(&l, (int32_t)sizeof(wasmos_fs_readdir_desc_t) - 1, path, &path_len) ==
              WASMOS_ERR_FS_BAD_ARGS,
          "smaller than a descriptor");
    CHECK(begin(&l, size - 1, path, &path_len) == WASMOS_ERR_FS_BAD_ARGS,
          "a path running past the request's size");
    ((wasmos_fs_readdir_desc_t*)(void*)g_req)->version = FS_READDIR_DESC_VERSION + 1u;
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_FS_BAD_ARGS, "another version");
    size = put_request("boot", 0u, 0u);
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_FS_BAD_ARGS, "no capacity");
    size = put_request("boot", 256u, 0u);
    CHECK(fs_listing_begin(&l, REQ_BUFFER, size, FSMGR, path, 4u, &path_len) ==
              WASMOS_ERR_FS_PATH_TOO_LONG,
          "a path longer than the backend takes");
    CHECK(fs_listing_begin(&l, REQ_BUFFER + 7, size, FSMGR, path, 64u, &path_len) ==
              WASMOS_ERR_FS_BUFFER,
          "a request buffer that cannot be read");
}

static void test_the_client_buffer_must_be_lent_by_the_requester_with_write(void) {
    fs_listing_t l;
    char path[64];
    uint32_t path_len = 0;
    const int32_t size = put_request("boot", 256u, 0u);
    g_out_lender = OTHER;
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_FS_NOT_LENT,
          "a buffer another context lent is refused");
    g_out_lender = FSMGR;
    g_out_rights = WASMOS_BUFFER_GRANT_READ;
    CHECK(begin(&l, size, path, &path_len) == WASMOS_ERR_FS_NOT_LENT,
          "as is one lent without WRITE");
    g_out_rights = WASMOS_BUFFER_GRANT_WRITE;
    CHECK(fs_listing_begin(&l, REQ_BUFFER, size, 0, path, 64u, &path_len) == WASMOS_ERR_FS_NOT_LENT,
          "and any buffer when the requester is unknown");
}

/* A channel request's ATTACHED or SLICE target is a range that starts at an
 * offset of the buffer: the lines land from there, within the range's
 * capacity, and nothing before the offset is touched. */
static void test_a_buffer_listing_writes_from_its_base_offset(void) {
    fs_listing_t l;
    const uint32_t base = 100u;
    memset(g_out, 0xAA, sizeof(g_out));
    fs_listing_init_buffer(&l, OUT_BUFFER, base, 256u, 0u);
    walk(&l);
    int32_t bytes = 0, entries = 0, next = -1;
    CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE, "it succeeds");
    fs_listing_reply(&l, &bytes, &entries, &next);
    CHECK(bytes == (int32_t)strlen(k_listing) && entries == DIR_COUNT && next == 0,
          "every entry is written and the listing is complete");
    CHECK(memcmp(g_out + base, k_listing, strlen(k_listing)) == 0, "the lines start at the base");
    int untouched = 1;
    for (uint32_t i = 0; i < base; ++i) {
        untouched &= g_out[i] == 0xAA;
    }
    CHECK(untouched, "nothing before the base is written");
    CHECK(g_out[base + strlen(k_listing)] == 0xAA, "nor anything past the lines");

    /* A range smaller than the listing ends the chunk at a whole line. */
    fs_listing_init_buffer(&l, OUT_BUFFER, base, 17u, 0u);
    walk(&l);
    fs_listing_reply(&l, &bytes, &entries, &next);
    CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE && bytes == 17 && entries == 2 && next == 2,
          "a short range holds the whole lines that fit and names the cursor");
}

/* An INLINE target is memory of the backend's, carried in the completion:
 * the lines go there, never into a buffer, and chunk like any other. */
static void test_an_inline_listing_writes_into_its_sink(void) {
    fs_listing_t l;
    uint8_t sink[64];
    memset(sink, 0, sizeof(sink));
    memset(g_out, 0xAA, sizeof(g_out));
    fs_listing_init_inline(&l, sink, 32u, 1u);
    walk(&l);
    int32_t bytes = 0, entries = 0, next = -1;
    CHECK(fs_listing_status(&l) == WASMOS_ERR_NONE, "it succeeds");
    fs_listing_reply(&l, &bytes, &entries, &next);
    const char want[] = "readme.txt\ncalculator.wap\n";
    CHECK(bytes == (int32_t)(sizeof(want) - 1u) && entries == 2 && next == 3,
          "the cursor skips, and the chunk ends at the sink's capacity");
    CHECK(memcmp(sink, want, sizeof(want) - 1u) == 0, "the lines are in the sink");
    CHECK(sink[sizeof(want) - 1u] == 0, "and nothing past them");
    CHECK(g_out[0] == 0xAA, "no buffer is written");
}

int main(void) {
    test_a_listing_that_fits_is_one_chunk();
    test_chunks_put_together_are_the_whole_listing();
    test_a_cursor_past_the_end_is_an_empty_complete_chunk();
    test_an_entry_that_cannot_fit_fails_the_listing();
    test_a_name_too_long_for_a_line_is_refused();
    test_a_malformed_request_is_refused();
    test_the_client_buffer_must_be_lent_by_the_requester_with_write();
    test_a_buffer_listing_writes_from_its_base_offset();
    test_an_inline_listing_writes_into_its_sink();
    if (g_failures != 0) {
        printf("test_fs_listing: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_fs_listing: ok\n");
    return 0;
}
