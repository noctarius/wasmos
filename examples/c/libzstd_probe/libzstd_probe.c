/* libzstd_probe - checks of libzstd.wlp (wasmos/libzstd.h and the zstd API of
 * zstd.h it exports; docs/architecture/41-dynamic-libraries.md): a
 * position-independent main module that takes the library from the sysroot
 * (-lzstd).
 *
 * Prints "libzstd_probe: <name> ok" for each check that matched its expected
 * answer, "libzstd_probe: <name> FAIL rc <code> <value>" with what it got for
 * one that did not, and then "libzstd_probe: <passed> passed <failed>
 * failed". The reference frames hold "hello hello hello hello hello": one
 * from CPython 3.15's compression.zstd (content size, no checksum), one from
 * the zstd 1.6.0 CLI (streamed: checksum, no content size). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libzstd.h"
#include "zstd.h"

#define DATA_LEN 16384u

static int g_passed;
static int g_failed;

static uint8_t g_data[DATA_LEN];
static uint8_t g_z[DATA_LEN + 512u];
static uint8_t g_back[DATA_LEN];

#define HELLO_LEN 29u
static const char k_hello[] = "hello hello hello hello hello";
static const uint8_t k_ref_sized[] = {0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65,
                                      0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c,
                                      0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11};
static const uint8_t k_ref_streamed[] = {0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00,
                                         0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x01, 0x00,
                                         0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a};
/* A skippable frame (RFC 8878 3.1.2) of 3 user bytes. */
static const uint8_t k_skippable[] = {0x50, 0x2a, 0x4d, 0x18, 0x03, 0x00, 0x00, 0x00, 1, 2, 3};

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("libzstd_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("libzstd_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

/* Compresses g_data at `level` and decompresses it again. */
static void round_trip(const char* name, int32_t level) {
    uint32_t len = 0u;
    int32_t rc = wasmos_zstd_compress(level, g_data, DATA_LEN, g_z, sizeof(g_z), &len);
    if (rc != WASMOS_ERR_NONE) {
        check(name, rc, WASMOS_ERR_NONE, 0, len);
        return;
    }
    uint32_t n = 0u;
    memset(g_back, 0, sizeof(g_back));
    rc = wasmos_zstd_decompress(g_z, len, g_back, sizeof(g_back), &n);
    check(name,
          rc,
          WASMOS_ERR_NONE,
          n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 && len < DATA_LEN / 4u,
          len);
}

/* Compresses g_data through a stream in 100-byte input and 64-byte output
 * steps, then decompresses it through another in 64- and 100-byte steps. */
static void streams(void) {
    wasmos_zstd_stream_t* s = NULL;
    int32_t rc = wasmos_zstd_compress_new(1, &s);
    uint32_t in = 0u, out = 0u;
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = DATA_LEN - in < 100u ? DATA_LEN - in : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_zstd_step(s,
                              g_data + in,
                              give,
                              &used,
                              g_z + out,
                              64u,
                              &made,
                              in + give == DATA_LEN ? WASMOS_ZSTD_FINISH : WASMOS_ZSTD_RUN);
        in += used;
        out += made;
    }
    wasmos_zstd_free(s);
    if (rc != WASMOS_ZSTD_END) {
        check("stream-compress", rc, WASMOS_ZSTD_END, 0, out);
        return;
    }
    check("stream-compress", rc, WASMOS_ZSTD_END, in == DATA_LEN, out);
    const uint32_t len = out;
    s = NULL;
    rc = wasmos_zstd_decompress_new(&s);
    in = 0u;
    out = 0u;
    memset(g_back, 0, sizeof(g_back));
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = len - in < 64u ? len - in : 64u;
        const uint32_t room = DATA_LEN - out < 100u ? DATA_LEN - out : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_zstd_step(s,
                              g_z + in,
                              give,
                              &used,
                              g_back + out,
                              room,
                              &made,
                              in + give == len ? WASMOS_ZSTD_FINISH : WASMOS_ZSTD_RUN);
        in += used;
        out += made;
    }
    wasmos_zstd_free(s);
    check("stream-decompress",
          rc,
          WASMOS_ZSTD_END,
          out == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          out);

    /* The CLI's frame asks for a 2 MiB window: refused by a stream capped
     * at 1 MiB before it allocates for it. */
    s = NULL;
    rc = wasmos_zstd_decompress_new(&s);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_zstd_set_window_max(s, 20u);
    }
    if (rc == WASMOS_ERR_NONE) {
        uint32_t used = 0u, made = 0u;
        rc = wasmos_zstd_step(s,
                              k_ref_streamed,
                              sizeof(k_ref_streamed),
                              &used,
                              g_back,
                              64u,
                              &made,
                              WASMOS_ZSTD_FINISH);
    }
    wasmos_zstd_free(s);
    check("window-max", rc, WASMOS_ERR_ZSTD_TOO_LARGE, 1, 0u);
}

int main(void) {
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        g_data[i] = (uint8_t)("libzstd.wlp on wasmos, "[i % 23u] + (i / 4096u));
    }
    uint8_t out[64];
    uint32_t n = 0u;
    uint64_t size = 0u;

    int32_t rc = wasmos_zstd_decompress(k_ref_sized, sizeof(k_ref_sized), out, 64u, &n);
    check("reference-sized", rc, 0, n == HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0, n);
    rc = wasmos_zstd_decompress(k_ref_streamed, sizeof(k_ref_streamed), out, 64u, &n);
    check("reference-streamed", rc, 0, n == HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0, n);
    rc = wasmos_zstd_content_size(k_ref_sized, sizeof(k_ref_sized), &size);
    check("content-size", rc, 0, size == HELLO_LEN, (uint32_t)size);
    rc = wasmos_zstd_content_size(k_ref_streamed, sizeof(k_ref_streamed), &size);
    check("size-unknown", rc, WASMOS_ERR_ZSTD_SIZE_UNKNOWN, 1, (uint32_t)size);
    uint8_t two[sizeof(k_ref_sized) + sizeof(k_skippable) + sizeof(k_ref_streamed)];
    memcpy(two, k_ref_sized, sizeof(k_ref_sized));
    memcpy(two + sizeof(k_ref_sized), k_skippable, sizeof(k_skippable));
    memcpy(two + sizeof(k_ref_sized) + sizeof(k_skippable), k_ref_streamed, sizeof(k_ref_streamed));
    uint32_t frame = 0u;
    rc = wasmos_zstd_frame_length(two, sizeof(two), &frame);
    check("frame-length", rc, 0, frame == sizeof(k_ref_sized), frame);
    rc = wasmos_zstd_decompress(two, sizeof(two), out, 64u, &n);
    check("concatenated",
          rc,
          0,
          n == 2u * HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0 &&
              memcmp(out + HELLO_LEN, k_hello, HELLO_LEN) == 0,
          n);

    round_trip("round-default", WASMOS_ZSTD_LEVEL_DEFAULT);
    round_trip("round-fast", -5);
    round_trip("round-strong", 19);
    streams();

    rc = wasmos_zstd_decompress(k_ref_streamed, sizeof(k_ref_streamed) - 1u, out, 64u, &n);
    check("truncated", rc, WASMOS_ERR_ZSTD_TRUNCATED, 1, n);
    uint8_t bad[sizeof(k_ref_streamed)];
    memcpy(bad, k_ref_streamed, sizeof(bad));
    bad[sizeof(bad) - 1u] ^= 1u;
    rc = wasmos_zstd_decompress(bad, sizeof(bad), out, 64u, &n);
    check("corrupt", rc, WASMOS_ERR_ZSTD_DATA, 1, n);
    /* An empty frame naming Dictionary_ID 5 (RFC 8878 3.1.1.1.3). */
    const uint8_t dict[] = {0x28, 0xb5, 0x2f, 0xfd, 0x01, 0x00, 0x05, 0x01, 0x00, 0x00};
    rc = wasmos_zstd_decompress(dict, sizeof(dict), out, 64u, &n);
    check("dictionary", rc, WASMOS_ERR_ZSTD_DICTIONARY, 1, n);
    /* An empty frame whose window descriptor asks for 2^31 bytes. */
    const uint8_t huge[] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0xa8, 0x01, 0x00, 0x00};
    rc = wasmos_zstd_decompress(huge, sizeof(huge), out, 64u, &n);
    check("too-large", rc, WASMOS_ERR_ZSTD_TOO_LARGE, 1, n);
    rc = wasmos_zstd_decompress(k_ref_sized, sizeof(k_ref_sized), out, HELLO_LEN - 1u, &n);
    check("no-space", rc, WASMOS_ERR_ZSTD_NO_SPACE, 1, n);
    rc = wasmos_zstd_compress(WASMOS_ZSTD_LEVEL_MAX + 1, g_data, 16u, g_z, sizeof(g_z), &n);
    check("invalid", rc, WASMOS_INVAL, 1, n);

    /* zstd's own API, exported by the library unchanged. */
    const size_t zlen = ZSTD_compress(g_z, sizeof(g_z), g_data, DATA_LEN, 9);
    memset(g_back, 0, sizeof(g_back));
    const size_t blen =
        ZSTD_isError(zlen) ? zlen : ZSTD_decompress(g_back, sizeof(g_back), g_z, zlen);
    check("zstd-api",
          ZSTD_isError(blen) ? (int32_t)ZSTD_getErrorCode(blen) : 0,
          0,
          blen == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 &&
              ZSTD_getFrameContentSize(g_z, zlen) == DATA_LEN,
          (uint32_t)zlen);

    printf("libzstd_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
