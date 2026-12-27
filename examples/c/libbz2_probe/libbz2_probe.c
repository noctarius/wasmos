/* libbz2_probe - checks of libbz2.wlp (wasmos/libbz2.h and the libbzip2 API
 * of bzlib.h it exports; docs/architecture/41-dynamic-libraries.md): a
 * position-independent main module that takes the library from the sysroot
 * (-lbz2).
 *
 * Prints "libbz2_probe: <name> ok" for each check that matched its expected
 * answer, "libbz2_probe: <name> FAIL rc <code> <value>" with what it got for
 * one that did not, and then "libbz2_probe: <passed> passed <failed>
 * failed". The reference stream holds "hello hello hello hello hello" as the
 * bzip2 1.0.8 CLI writes it at -9 (CPython's bz2 writes the same bytes). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bzlib.h"
#include "wasmos/api.h"
#include "wasmos/libbz2.h"

#define DATA_LEN 16384u

static int g_passed;
static int g_failed;

static uint8_t g_data[DATA_LEN];
static uint8_t g_z[DATA_LEN + 1024u];
static uint8_t g_back[DATA_LEN];

#define HELLO_LEN 29u
static const char k_hello[] = "hello hello hello hello hello";
static const uint8_t k_ref_hello[] = {
    0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
    0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
    0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04};

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("libbz2_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("libbz2_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

/* Compresses g_data at `level` and decompresses it again. */
static void round_trip(const char* name, int32_t level) {
    uint32_t len = 0u;
    int32_t rc = wasmos_bz2_compress(level, g_data, DATA_LEN, g_z, sizeof(g_z), &len);
    if (rc != WASMOS_ERR_NONE) {
        check(name, rc, WASMOS_ERR_NONE, 0, len);
        return;
    }
    uint32_t n = 0u;
    memset(g_back, 0, sizeof(g_back));
    rc = wasmos_bz2_decompress(g_z, len, g_back, sizeof(g_back), &n);
    check(name,
          rc,
          WASMOS_ERR_NONE,
          n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 && len < DATA_LEN / 4u,
          len);
}

/* Compresses g_data through a stream in 100-byte input and 64-byte output
 * steps, then decompresses it through a small-memory stream in 64- and
 * 100-byte steps. */
static void streams(void) {
    wasmos_bz2_stream_t* s = NULL;
    int32_t rc = wasmos_bz2_compress_new(1, &s);
    uint32_t in = 0u, out = 0u;
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = DATA_LEN - in < 100u ? DATA_LEN - in : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_bz2_step(s,
                             g_data + in,
                             give,
                             &used,
                             g_z + out,
                             64u,
                             &made,
                             in + give == DATA_LEN ? WASMOS_BZ2_FINISH : WASMOS_BZ2_RUN);
        in += used;
        out += made;
    }
    wasmos_bz2_free(s);
    if (rc != WASMOS_BZ2_END) {
        check("stream-compress", rc, WASMOS_BZ2_END, 0, out);
        return;
    }
    check("stream-compress", rc, WASMOS_BZ2_END, in == DATA_LEN, out);
    const uint32_t len = out;
    s = NULL;
    rc = wasmos_bz2_decompress_new(WASMOS_BZ2_SMALL, &s);
    in = 0u;
    out = 0u;
    memset(g_back, 0, sizeof(g_back));
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = len - in < 64u ? len - in : 64u;
        const uint32_t room = DATA_LEN - out < 100u ? DATA_LEN - out : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_bz2_step(s,
                             g_z + in,
                             give,
                             &used,
                             g_back + out,
                             room,
                             &made,
                             in + give == len ? WASMOS_BZ2_FINISH : WASMOS_BZ2_RUN);
        in += used;
        out += made;
    }
    wasmos_bz2_free(s);
    check("stream-decompress",
          rc,
          WASMOS_BZ2_END,
          out == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          out);

    /* The reference stream's header asks for 900 000-byte blocks: refused by
     * a stream capped at level 1 before it allocates for them. */
    s = NULL;
    rc = wasmos_bz2_decompress_new(0u, &s);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_bz2_set_block_max(s, 1u);
    }
    if (rc == WASMOS_ERR_NONE) {
        uint32_t used = 0u, made = 0u;
        rc = wasmos_bz2_step(
            s, k_ref_hello, sizeof(k_ref_hello), &used, g_back, 64u, &made, WASMOS_BZ2_FINISH);
    }
    wasmos_bz2_free(s);
    check("block-max", rc, WASMOS_ERR_BZIP2_TOO_LARGE, 1, 0u);
}

int main(void) {
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        g_data[i] = (uint8_t)("libbz2.wlp on wasmos, "[i % 22u] + (i / 4096u));
    }
    uint8_t out[64];
    uint32_t n = 0u;

    int32_t rc = wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, 64u, &n);
    check("reference", rc, 0, n == HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0, n);
    uint8_t two[2u * sizeof(k_ref_hello) + 4u];
    memcpy(two, k_ref_hello, sizeof(k_ref_hello));
    memcpy(two + sizeof(k_ref_hello), k_ref_hello, sizeof(k_ref_hello));
    rc = wasmos_bz2_decompress(two, 2u * sizeof(k_ref_hello), out, 64u, &n);
    check("concatenated",
          rc,
          0,
          n == 2u * HELLO_LEN && memcmp(out, k_hello, HELLO_LEN) == 0 &&
              memcmp(out + HELLO_LEN, k_hello, HELLO_LEN) == 0,
          n);
    memcpy(two + sizeof(k_ref_hello), "junk", 4u);
    rc = wasmos_bz2_decompress(two, sizeof(k_ref_hello) + 4u, out, 64u, &n);
    check("trailing", rc, WASMOS_ERR_BZIP2_TRAILING, 1, n);

    round_trip("round-default", WASMOS_BZ2_LEVEL_DEFAULT);
    round_trip("round-fast", WASMOS_BZ2_LEVEL_MIN);
    streams();

    rc = wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello) - 1u, out, 64u, &n);
    check("truncated", rc, WASMOS_ERR_BZIP2_TRUNCATED, 1, n);
    uint8_t bad[sizeof(k_ref_hello)];
    memcpy(bad, k_ref_hello, sizeof(bad));
    bad[sizeof(bad) - 2u] ^= 1u;
    rc = wasmos_bz2_decompress(bad, sizeof(bad), out, 64u, &n);
    check("corrupt", rc, WASMOS_ERR_BZIP2_DATA, 1, n);
    rc = wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, HELLO_LEN - 1u, &n);
    check("no-space", rc, WASMOS_ERR_BZIP2_NO_SPACE, 1, n);
    rc = wasmos_bz2_compress(WASMOS_BZ2_LEVEL_MAX + 1, g_data, 16u, g_z, sizeof(g_z), &n);
    check("invalid", rc, WASMOS_INVAL, 1, n);

    /* libbzip2's own API, exported by the library unchanged. */
    unsigned int zlen = sizeof(g_z);
    unsigned int blen = sizeof(g_back);
    int ret = BZ2_bzBuffToBuffCompress((char*)g_z, &zlen, (char*)g_data, DATA_LEN, 5, 0, 0);
    memset(g_back, 0, sizeof(g_back));
    if (ret == BZ_OK) {
        ret = BZ2_bzBuffToBuffDecompress((char*)g_back, &blen, (char*)g_z, zlen, 0, 0);
    }
    check("bzip2-api",
          ret,
          BZ_OK,
          blen == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 &&
              strncmp(BZ2_bzlibVersion(), "1.0.8", 5u) == 0,
          zlen);

    printf("libbz2_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
