/* libz_probe - checks of libz.wlp (wasmos/libz.h and the zlib API of zlib.h
 * it exports; docs/architecture/41-dynamic-libraries.md): a
 * position-independent main module that takes the library from the sysroot
 * (-lz).
 *
 * Prints "libz_probe: <name> ok" for each check that matched its expected
 * answer, "libz_probe: <name> FAIL rc <code> <value>" with what it got for one
 * that did not, and then "libz_probe: <passed> passed <failed> failed". The
 * reference streams are CPython's zlib.compress(b"hello") and
 * gzip.compress(b"hello", mtime=0); the check values are the published ones
 * cited at each check. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libz.h"
#include "zlib.h"

#define DATA_LEN 16384u

static int g_passed;
static int g_failed;

static uint8_t g_data[DATA_LEN];
static uint8_t g_z[DATA_LEN + 256u];
static uint8_t g_back[DATA_LEN];

static const uint8_t k_zlib_hello[] = {
    0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15};
static const uint8_t k_gzip_hello[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0xff, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x86,
                                       0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00};

/* Records check `name`: passed when `rc` is `want_rc` and `ok` holds; `value`
 * is printed with a failure. */
static void check(const char* name, int32_t rc, int32_t want_rc, int ok, uint32_t value) {
    if (rc == want_rc && ok) {
        ++g_passed;
        printf("libz_probe: %s ok\n", name);
        return;
    }
    ++g_failed;
    printf("libz_probe: %s FAIL rc %d %u\n", name, (int)rc, (unsigned)value);
}

/* Compresses g_data in `format` and decompresses it again. */
static void round_trip(const char* name, uint32_t format) {
    uint32_t len = 0u;
    int32_t rc =
        wasmos_z_compress(format, WASMOS_Z_LEVEL_DEFAULT, g_data, DATA_LEN, g_z, sizeof(g_z), &len);
    if (rc != WASMOS_ERR_NONE) {
        check(name, rc, WASMOS_ERR_NONE, 0, len);
        return;
    }
    uint32_t n = 0u;
    memset(g_back, 0, sizeof(g_back));
    rc = wasmos_z_decompress(format, g_z, len, g_back, sizeof(g_back), &n);
    check(name,
          rc,
          WASMOS_ERR_NONE,
          n == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 && len < DATA_LEN / 4u,
          len);
}

/* Compresses g_data through a stream in 100-byte input and 64-byte output
 * steps, then decompresses it through another in 64- and 100-byte steps. */
static void streams(void) {
    wasmos_z_stream_t* s = NULL;
    int32_t rc = wasmos_z_deflate_new(WASMOS_Z_GZIP, 6, &s);
    uint32_t in = 0u, out = 0u;
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = DATA_LEN - in < 100u ? DATA_LEN - in : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_z_step(s,
                           g_data + in,
                           give,
                           &used,
                           g_z + out,
                           64u,
                           &made,
                           in + give == DATA_LEN ? WASMOS_Z_FINISH : WASMOS_Z_RUN);
        in += used;
        out += made;
    }
    wasmos_z_free(s);
    if (rc != WASMOS_Z_END) {
        check("stream-deflate", rc, WASMOS_Z_END, 0, out);
        return;
    }
    check("stream-deflate", rc, WASMOS_Z_END, in == DATA_LEN, out);
    const uint32_t len = out;
    s = NULL;
    rc = wasmos_z_inflate_new(WASMOS_Z_AUTO, &s);
    in = 0u;
    out = 0u;
    memset(g_back, 0, sizeof(g_back));
    while (rc == WASMOS_ERR_NONE) {
        const uint32_t give = len - in < 64u ? len - in : 64u;
        const uint32_t room = DATA_LEN - out < 100u ? DATA_LEN - out : 100u;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_z_step(s,
                           g_z + in,
                           give,
                           &used,
                           g_back + out,
                           room,
                           &made,
                           in + give == len ? WASMOS_Z_FINISH : WASMOS_Z_RUN);
        in += used;
        out += made;
    }
    wasmos_z_free(s);
    check("stream-inflate",
          rc,
          WASMOS_Z_END,
          out == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0,
          out);
}

int main(void) {
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        g_data[i] = (uint8_t)("libz.wlp on wasmos, "[i % 20u] + (i / 4096u));
    }
    uint8_t out[64];
    uint32_t n = 0u;

    /* The CRC-32 check value of "123456789" (ISO-HDLC) and the Adler-32 of
     * "Wikipedia". */
    uint32_t v = wasmos_z_crc32(0u, (const uint8_t*)"123456789", 9u);
    check("crc32", 0, 0, v == 0xcbf43926u, v);
    v = wasmos_z_adler32(1u, (const uint8_t*)"Wikipedia", 9u);
    check("adler32", 0, 0, v == 0x11e60398u, v);

    int32_t rc =
        wasmos_z_decompress(WASMOS_Z_ZLIB, k_zlib_hello, sizeof(k_zlib_hello), out, 64u, &n);
    check("zlib-reference", rc, 0, n == 5u && memcmp(out, "hello", 5) == 0, n);
    rc = wasmos_z_decompress(WASMOS_Z_GZIP, k_gzip_hello, sizeof(k_gzip_hello), out, 64u, &n);
    check("gzip-reference", rc, 0, n == 5u && memcmp(out, "hello", 5) == 0, n);
    rc = wasmos_z_decompress(WASMOS_Z_AUTO, k_gzip_hello, sizeof(k_gzip_hello), out, 64u, &n);
    check("auto-gzip", rc, 0, n == 5u, n);

    round_trip("round-deflate", WASMOS_Z_DEFLATE);
    round_trip("round-zlib", WASMOS_Z_ZLIB);
    round_trip("round-gzip", WASMOS_Z_GZIP);
    streams();

    uint8_t bad[sizeof(k_zlib_hello) + 1];
    rc = wasmos_z_decompress(WASMOS_Z_ZLIB, k_zlib_hello, sizeof(k_zlib_hello) - 1u, out, 64u, &n);
    check("truncated", rc, WASMOS_ERR_ZLIB_TRUNCATED, 1, n);
    memcpy(bad, k_zlib_hello, sizeof(k_zlib_hello));
    bad[sizeof(k_zlib_hello) - 1] ^= 1u;
    rc = wasmos_z_decompress(WASMOS_Z_ZLIB, bad, sizeof(k_zlib_hello), out, 64u, &n);
    check("corrupt", rc, WASMOS_ERR_ZLIB_DATA, 1, n);
    /* CMF 0x78, FLG 0x20: a preset dictionary (RFC 1950 2.2). */
    const uint8_t dict[] = {0x78, 0x20, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00};
    rc = wasmos_z_decompress(WASMOS_Z_ZLIB, dict, sizeof(dict), out, 64u, &n);
    check("dictionary", rc, WASMOS_ERR_ZLIB_DICTIONARY, 1, n);
    memcpy(bad, k_zlib_hello, sizeof(k_zlib_hello));
    bad[sizeof(k_zlib_hello)] = 0u;
    rc = wasmos_z_decompress(WASMOS_Z_ZLIB, bad, sizeof(bad), out, 64u, &n);
    check("trailing", rc, WASMOS_ERR_ZLIB_TRAILING, 1, n);
    rc = wasmos_z_decompress(WASMOS_Z_ZLIB, k_zlib_hello, sizeof(k_zlib_hello), out, 4u, &n);
    check("no-space", rc, WASMOS_ERR_ZLIB_NO_SPACE, 1, n);
    rc = wasmos_z_compress(WASMOS_Z_AUTO, 6, g_data, 16u, g_z, sizeof(g_z), &n);
    check("invalid", rc, WASMOS_INVAL, 1, n);

    /* zlib's own API, exported by the library unchanged. */
    uLongf zlen = sizeof(g_z);
    rc = compress2(g_z, &zlen, g_data, DATA_LEN, 9);
    uLongf blen = sizeof(g_back);
    memset(g_back, 0, sizeof(g_back));
    const int32_t urc = rc == Z_OK ? uncompress(g_back, &blen, g_z, zlen) : rc;
    check("zlib-api",
          urc,
          Z_OK,
          blen == DATA_LEN && memcmp(g_back, g_data, DATA_LEN) == 0 &&
              crc32(0L, (const Bytef*)"123456789", 9u) == 0xcbf43926u,
          (uint32_t)zlen);

    printf("libz_probe: %d passed %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
