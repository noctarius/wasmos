/* liblzma_probe - checks of liblzma.wlp (wasmos/liblzma.h and the liblzma API
 * of lzma.h it exports; docs/architecture/41-dynamic-libraries.md): a
 * position-independent main module that takes the library from the sysroot
 * (-llzma).
 *
 * Prints "liblzma_probe: <name> ok" for each check that matched its expected
 * answer, "liblzma_probe: <name> FAIL rc <code> <value>" with what it got for
 * one that did not, and then "liblzma_probe: <passed> passed <failed>
 * failed". The reference stream holds "hello hello hello hello hello" as the
 * xz 5.8.5 CLI writes it at its defaults with -T1 (preset 6, CRC64; CPython's
 * lzma writes the same bytes). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lzma.h"
#include "wasmos/api.h"
#include "wasmos/liblzma.h"

#define DATA_LEN 16384u

static int g_passed;
static int g_failed;

static uint8_t g_data[DATA_LEN];
static uint8_t g_z[DATA_LEN + 1024u];
static uint8_t g_back[DATA_LEN];

#define HELLO_LEN 29u
static const char k_hello[] = "hello hello hello hello hello";
static const uint8_t k_ref_hello[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21,
    0x01, 0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d,
    0x00, 0x34, 0x19, 0x49, 0xee, 0x8d, 0xe9, 0x57, 0x3a, 0xc6, 0xaf, 0x00, 0x00, 0x00, 0x64,
    0x78, 0x33, 0x6b, 0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e,
    0x1f, 0xb6, 0xf3, 0x7d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a};
/* The offset of k_ref_hello's CRC64 check value. */
#define REF_HELLO_CHECK 44u
/* Bytes after a stream that begin no other. */
static const uint8_t k_junk[4] = {'j', 'u', 'n', 'k'};

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("liblzma_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("liblzma_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

/* Compresses g_data at `preset` with `check_type` and decompresses it
 * again. */
static void round_trip(const char* name, uint32_t preset, uint32_t check_type) {
    uint32_t len = 0u;
    int32_t rc = wasmos_lzma_compress(preset, check_type, g_data, DATA_LEN, g_z, sizeof(g_z), &len);
    if (rc != WASMOS_ERR_NONE) {
        check(name, rc, WASMOS_ERR_NONE, 0, len);
        return;
    }
    uint32_t n = 0u;
    memset(g_back, 0, sizeof(g_back));
    rc = wasmos_lzma_decompress(g_z, len, g_back, sizeof(g_back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check(name,
          rc,
          WASMOS_ERR_NONE,
          n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 && len < DATA_LEN / 4u,
          len);
}

/* Compresses g_data through a stream in 100-byte input and 64-byte output
 * steps, then decompresses it through a stream in 64- and 100-byte steps. */
static void streams(void) {
    wasmos_lzma_stream_t* s = NULL;
    int32_t rc = wasmos_lzma_compress_new(0u, WASMOS_LZMA_CHECK_CRC32, &s);
    uint32_t in = 0u, out = 0u;
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = DATA_LEN - in < 100u ? DATA_LEN - in : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_lzma_step(s,
                              g_data + in,
                              give,
                              &used,
                              g_z + out,
                              64u,
                              &made,
                              in + give == DATA_LEN ? WASMOS_LZMA_FINISH : WASMOS_LZMA_RUN);
        in += used;
        out += made;
    }
    wasmos_lzma_free(s);
    if (rc != WASMOS_LZMA_END) {
        check("stream-compress", rc, WASMOS_LZMA_END, 0, out);
        return;
    }
    check("stream-compress", rc, WASMOS_LZMA_END, in == DATA_LEN, out);
    const uint32_t len = out;
    s = NULL;
    rc = wasmos_lzma_decompress_new(&s);
    in = 0u;
    out = 0u;
    memset(g_back, 0, sizeof(g_back));
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = len - in < 64u ? len - in : 64u;
        const uint32_t room = DATA_LEN - out < 100u ? DATA_LEN - out : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_lzma_step(s,
                              g_z + in,
                              give,
                              &used,
                              g_back + out,
                              room,
                              &made,
                              in + give == len ? WASMOS_LZMA_FINISH : WASMOS_LZMA_RUN);
        in += used;
        out += made;
    }
    wasmos_lzma_free(s);
    check("stream-decompress",
          rc,
          WASMOS_LZMA_END,
          out == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          out);

    /* The reference stream needs its 8 MiB dictionary: refused by a stream
     * limited to 1 MiB before the decoder allocates it. */
    s = NULL;
    rc = wasmos_lzma_decompress_new(&s);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_lzma_set_memlimit(s, 1u << 20);
    }
    if (rc == WASMOS_ERR_NONE) {
        uint32_t used = 0u, made = 0u;
        rc = wasmos_lzma_step(
            s, k_ref_hello, sizeof(k_ref_hello), &used, g_back, 64u, &made, WASMOS_LZMA_FINISH);
    }
    wasmos_lzma_free(s);
    check("memlimit", rc, WASMOS_ERR_LZMA_TOO_LARGE, 1, 0u);
}

int main(void) {
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        g_data[i] = (uint8_t)("liblzma.wlp on wasmos, "[i % 23u] + (i / 4096u));
    }
    uint8_t out[64];
    uint32_t n = 0u;

    int32_t rc = wasmos_lzma_decompress(
        k_ref_hello, sizeof(k_ref_hello), out, 64u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("reference", rc, 0, n == HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0, n);
    /* Two streams with four bytes of stream padding between them. */
    uint8_t two[2u * sizeof(k_ref_hello) + 4u];
    memcpy(two, k_ref_hello, sizeof(k_ref_hello));
    memset(two + sizeof(k_ref_hello), 0, 4u);
    memcpy(two + sizeof(k_ref_hello) + 4u, k_ref_hello, sizeof(k_ref_hello));
    rc = wasmos_lzma_decompress(two, sizeof(two), out, 64u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("multi-stream",
          rc,
          0,
          n == 2u * HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0 &&
              memcmp(out + HELLO_LEN, k_hello, HELLO_LEN) == 0,
          n);
    memcpy(two + sizeof(k_ref_hello), k_junk, sizeof(k_junk));
    rc = wasmos_lzma_decompress(
        two, sizeof(k_ref_hello) + 4u, out, 64u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("trailing", rc, WASMOS_ERR_LZMA_TRAILING, 1, n);

    round_trip("round-fast", 0u, WASMOS_LZMA_CHECK_CRC64);
    round_trip("round-sha256", 1u, WASMOS_LZMA_CHECK_SHA256);
    streams();

    rc = wasmos_lzma_decompress(
        k_ref_hello, sizeof(k_ref_hello) - 1u, out, 64u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("truncated", rc, WASMOS_ERR_LZMA_TRUNCATED, 1, n);
    uint8_t bad[sizeof(k_ref_hello)];
    memcpy(bad, k_ref_hello, sizeof(bad));
    bad[REF_HELLO_CHECK] ^= 1u;
    rc = wasmos_lzma_decompress(bad, sizeof(bad), out, 64u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("bad-check", rc, WASMOS_ERR_LZMA_DATA, 1, n);
    rc = wasmos_lzma_decompress(
        k_ref_hello, sizeof(k_ref_hello), out, HELLO_LEN - 1u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
    check("no-space", rc, WASMOS_ERR_LZMA_NO_SPACE, 1, n);
    rc = wasmos_lzma_compress(
        WASMOS_LZMA_PRESET_MAX + 1u, WASMOS_LZMA_CHECK_CRC64, g_data, 16u, g_z, sizeof(g_z), &n);
    check("invalid", rc, WASMOS_INVAL, 1, n);

    /* liblzma's own API, exported by the library unchanged: the .lzma format
     * of lzma_alone_encoder / lzma_alone_decoder. */
    lzma_options_lzma opt;
    lzma_stream strm = LZMA_STREAM_INIT;
    lzma_ret ret =
        lzma_lzma_preset(&opt, 0u) ? LZMA_OPTIONS_ERROR : lzma_alone_encoder(&strm, &opt);
    size_t zlen = 0u;
    if (ret == LZMA_OK) {
        strm.next_in = g_data;
        strm.avail_in = DATA_LEN;
        strm.next_out = g_z;
        strm.avail_out = sizeof(g_z);
        ret = lzma_code(&strm, LZMA_FINISH);
        zlen = sizeof(g_z) - strm.avail_out;
    }
    lzma_end(&strm);
    size_t blen = 0u;
    memset(g_back, 0, sizeof(g_back));
    if (ret == LZMA_STREAM_END) {
        ret = lzma_alone_decoder(&strm, 1u << 20);
    }
    if (ret == LZMA_OK) {
        strm.next_in = g_z;
        strm.avail_in = zlen;
        strm.next_out = g_back;
        strm.avail_out = sizeof(g_back);
        ret = lzma_code(&strm, LZMA_FINISH);
        blen = sizeof(g_back) - strm.avail_out;
    }
    lzma_end(&strm);
    check("lzma-api",
          (int32_t)ret,
          (int32_t)LZMA_STREAM_END,
          blen == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 &&
              strcmp(lzma_version_string(), "5.8.5") == 0,
          (uint32_t)zlen);

    printf("liblzma_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
