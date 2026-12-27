/* Host unit test for libz (src/libz/include/wasmos/libz.h), the deflate, zlib
 * and gzip compression libz.wlp exports to every language, and for the zlib
 * API (zlib.h) it exports beside it.
 *
 * These cases pin the header's contract: a round trip in every format and at
 * every level, interoperation with zlib's own API and with streams reference
 * zlib wrote, the published check values, the bound, and the packed code each
 * refusal answers -- every truncation of a valid stream, a corrupt check
 * value, a bad header, a preset dictionary, trailing bytes, a short output
 * buffer and an invalid argument -- for the one-shot calls and for streams
 * moved in small steps.
 *
 * libz.c is compiled into this binary with zlib-ng in the configuration
 * libz.wlp is built with (scripts/buildgen/zlib_sources.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/libz.h"
#include "zlib.h"

#define DATA_LEN 70000u

/* A text-like buffer: runs and repeats that compress, with bytes of an LCG
 * between them that do not. */
static uint8_t g_data[DATA_LEN];
/* Pseudo-random bytes, which do not compress. */
static uint8_t g_noise[DATA_LEN];

static void fill(void) {
    uint32_t x = 12345u;
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        x = x * 1103515245u + 12345u;
        g_noise[i] = (uint8_t)(x >> 16);
        g_data[i] = (i % 97u) < 60u ? (uint8_t)("wasmos libz "[i % 12u]) : g_noise[i];
    }
}

static const uint32_t k_formats[] = {WASMOS_Z_DEFLATE, WASMOS_Z_ZLIB, WASMOS_Z_GZIP};
static const int32_t k_levels[] = {WASMOS_Z_LEVEL_DEFAULT, 0, 1, 2, 4, 6, 9};

/* zlib.compress(b"hello") of CPython's reference zlib (level 6). */
static const uint8_t k_zlib_hello[] = {
    0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x06, 0x2c, 0x02, 0x15};
/* gzip.compress(b"hello", mtime=0) of CPython's reference zlib. */
static const uint8_t k_gzip_hello[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0xff, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00, 0x86,
                                       0xa6, 0x10, 0x36, 0x05, 0x00, 0x00, 0x00};

/* Compresses `src` with the one-shot call into a malloc'd buffer of the
 * bound's size; returns it with its length in *len, or NULL. */
static uint8_t* compress_all(uint32_t format, int32_t level, const uint8_t* src, uint32_t n,
                             uint32_t* len) {
    const uint32_t cap = wasmos_z_bound(format, n);
    uint8_t* out = (uint8_t*)malloc(cap ? cap : 1u);
    if (!out || wasmos_z_compress(format, level, src, n, out, cap, len) != WASMOS_ERR_NONE) {
        free(out);
        return NULL;
    }
    return out;
}

/* Every format at every level, of compressible and incompressible input,
 * decompresses to the input; zlib and gzip also as WASMOS_Z_AUTO. Each fits
 * the bound. */
static int test_round_trip(void) {
    static uint8_t back[DATA_LEN];
    const uint8_t* inputs[] = {g_data, g_noise};
    for (size_t f = 0; f < sizeof(k_formats) / sizeof(k_formats[0]); ++f) {
        for (size_t l = 0; l < sizeof(k_levels) / sizeof(k_levels[0]); ++l) {
            for (int i = 0; i < 2; ++i) {
                uint32_t len = 0u;
                uint8_t* z = compress_all(k_formats[f], k_levels[l], inputs[i], DATA_LEN, &len);
                if (!z)
                    return __LINE__;
                if (len > wasmos_z_bound(k_formats[f], DATA_LEN))
                    return __LINE__;
                if (i == 0 && k_levels[l] != 0 && len >= DATA_LEN / 2u)
                    return __LINE__;
                uint32_t n = 0u;
                if (wasmos_z_decompress(k_formats[f], z, len, back, DATA_LEN, &n) != 0 ||
                    n != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                    return __LINE__;
                if (k_formats[f] != WASMOS_Z_DEFLATE) {
                    memset(back, 0, DATA_LEN);
                    if (wasmos_z_decompress(WASMOS_Z_AUTO, z, len, back, DATA_LEN, &n) != 0 ||
                        n != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                        return __LINE__;
                }
                free(z);
            }
        }
    }
    return 0;
}

/* An empty input compresses to a valid stream that decompresses to nothing,
 * with NULL buffers of length 0 allowed. */
static int test_empty(void) {
    for (size_t f = 0; f < sizeof(k_formats) / sizeof(k_formats[0]); ++f) {
        uint8_t z[64];
        uint32_t len = 0u;
        if (wasmos_z_compress(k_formats[f], 6, NULL, 0u, z, sizeof(z), &len) != 0 || len == 0u)
            return __LINE__;
        uint32_t n = 99u;
        if (wasmos_z_decompress(k_formats[f], z, len, NULL, 0u, &n) != 0 || n != 0u)
            return __LINE__;
    }
    return 0;
}

/* Streams reference zlib wrote decompress, and zlib's own API reads what the
 * library writes and writes what it reads. */
static int test_reference_interop(void) {
    uint8_t out[16];
    uint32_t n = 0u;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, k_zlib_hello, sizeof(k_zlib_hello), out, 5u, &n) != 0 ||
        n != 5u || memcmp(out, "hello", 5) != 0)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_GZIP, k_gzip_hello, sizeof(k_gzip_hello), out, 5u, &n) != 0 ||
        n != 5u || memcmp(out, "hello", 5) != 0)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_AUTO, k_gzip_hello, sizeof(k_gzip_hello), out, 16u, &n) != 0 ||
        n != 5u)
        return __LINE__;

    /* compress2 (zlib format) -> wasmos_z_decompress. */
    static uint8_t z[DATA_LEN + 1024u];
    static uint8_t back[DATA_LEN];
    uLongf zlen = sizeof(z);
    if (compress2(z, &zlen, g_data, DATA_LEN, 9) != Z_OK)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, z, (uint32_t)zlen, back, DATA_LEN, &n) != 0 ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;

    /* wasmos_z_compress (gzip) -> inflateInit2(15 + 16). */
    uint32_t glen = 0u;
    uint8_t* g = compress_all(WASMOS_Z_GZIP, 1, g_data, DATA_LEN, &glen);
    if (!g)
        return __LINE__;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 15 + 16) != Z_OK)
        return __LINE__;
    zs.next_in = g;
    zs.avail_in = glen;
    zs.next_out = back;
    zs.avail_out = DATA_LEN;
    const int ret = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    free(g);
    if (ret != Z_STREAM_END || zs.total_out != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    return 0;
}

/* The published check values: CRC-32 of "123456789" is 0xcbf43926 (the
 * ISO-HDLC check), Adler-32 of "Wikipedia" is 0x11e60398; both continue
 * across split buffers, and a NULL buffer leaves the value. */
static int test_checksums(void) {
    const uint8_t* digits = (const uint8_t*)"123456789";
    if (wasmos_z_crc32(0u, digits, 9u) != 0xcbf43926u)
        return __LINE__;
    if (wasmos_z_crc32(wasmos_z_crc32(0u, digits, 4u), digits + 4, 5u) != 0xcbf43926u)
        return __LINE__;
    const uint8_t* wiki = (const uint8_t*)"Wikipedia";
    if (wasmos_z_adler32(1u, wiki, 9u) != 0x11e60398u)
        return __LINE__;
    if (wasmos_z_adler32(wasmos_z_adler32(1u, wiki, 3u), wiki + 3, 6u) != 0x11e60398u)
        return __LINE__;
    if (wasmos_z_crc32(0x1234u, NULL, 5u) != 0x1234u || wasmos_z_adler32(7u, NULL, 5u) != 7u)
        return __LINE__;
    return 0;
}

/* The bound grows with the container, refuses an unknown format, and is 0
 * where it would pass 4 GiB - 1. */
static int test_bound(void) {
    const uint32_t raw = wasmos_z_bound(WASMOS_Z_DEFLATE, 1000u);
    if (raw < 1000u || wasmos_z_bound(WASMOS_Z_ZLIB, 1000u) != raw + 6u ||
        wasmos_z_bound(WASMOS_Z_GZIP, 1000u) != raw + 18u)
        return __LINE__;
    if (wasmos_z_bound(WASMOS_Z_AUTO, 1000u) != 0u || wasmos_z_bound(9u, 1000u) != 0u)
        return __LINE__;
    if (wasmos_z_bound(WASMOS_Z_DEFLATE, 0xffffffffu) != 0u)
        return __LINE__;
    if (wasmos_z_bound(WASMOS_Z_DEFLATE, 0u) == 0u)
        return __LINE__;
    return 0;
}

/* Every proper prefix of a valid zlib and gzip stream is TRUNCATED, one-shot
 * and through a stream told the input is the last. */
static int test_every_truncation(void) {
    static uint8_t back[DATA_LEN];
    const uint32_t formats[] = {WASMOS_Z_ZLIB, WASMOS_Z_GZIP, WASMOS_Z_DEFLATE};
    for (size_t f = 0; f < 3; ++f) {
        uint32_t len = 0u;
        uint8_t* z = compress_all(formats[f], 6, g_data, 4096u, &len);
        if (!z)
            return __LINE__;
        for (uint32_t cut = 0; cut < len; ++cut) {
            uint32_t n = 7u;
            if (wasmos_z_decompress(formats[f], z, cut, back, DATA_LEN, &n) !=
                    WASMOS_ERR_ZLIB_TRUNCATED ||
                n != 0u) {
                printf("[fail] format %u cut %u of %u\n", formats[f], cut, len);
                return __LINE__;
            }
            wasmos_z_stream_t* s = NULL;
            if (wasmos_z_inflate_new(formats[f], &s) != 0)
                return __LINE__;
            uint32_t used = 0u, made = 0u;
            const int32_t rc =
                wasmos_z_step(s, z, cut, &used, back, DATA_LEN, &made, WASMOS_Z_FINISH);
            wasmos_z_free(s);
            if (rc != WASMOS_ERR_ZLIB_TRUNCATED || used != cut)
                return __LINE__;
        }
        free(z);
    }
    return 0;
}

/* A corrupt check value is DATA, as are a bad header, a bad block type and
 * bytes that are no stream at all; a preset dictionary is DICTIONARY. */
static int test_corrupt(void) {
    uint8_t buf[64];
    uint8_t out[64];
    uint32_t n = 0u;
    /* The Adler-32's last byte. */
    memcpy(buf, k_zlib_hello, sizeof(k_zlib_hello));
    buf[sizeof(k_zlib_hello) - 1] ^= 0x01u;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, buf, sizeof(k_zlib_hello), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* The gzip CRC-32, then the gzip length. */
    memcpy(buf, k_gzip_hello, sizeof(k_gzip_hello));
    buf[sizeof(k_gzip_hello) - 8] ^= 0x80u;
    if (wasmos_z_decompress(WASMOS_Z_GZIP, buf, sizeof(k_gzip_hello), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    memcpy(buf, k_gzip_hello, sizeof(k_gzip_hello));
    buf[sizeof(k_gzip_hello) - 4] = 6u;
    if (wasmos_z_decompress(WASMOS_Z_GZIP, buf, sizeof(k_gzip_hello), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* The zlib header's check bits (RFC 1950 2.2, FCHECK). */
    memcpy(buf, k_zlib_hello, sizeof(k_zlib_hello));
    buf[1] ^= 0x01u;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, buf, sizeof(k_zlib_hello), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* A raw deflate block of the reserved type 3 (RFC 1951 3.2.3). */
    const uint8_t reserved[] = {0x07, 0x00, 0x00};
    if (wasmos_z_decompress(WASMOS_Z_DEFLATE, reserved, 3u, out, 64u, &n) != WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* Neither zlib nor gzip. */
    const uint8_t junk[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    if (wasmos_z_decompress(WASMOS_Z_AUTO, junk, 6u, out, 64u, &n) != WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_GZIP, k_zlib_hello, sizeof(k_zlib_hello), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* CMF 0x78, FLG 0x20: FDICT set, FCHECK valid; then a dictionary id. */
    const uint8_t dict[] = {0x78, 0x20, 0x00, 0x00, 0x00, 0x01, 0x03, 0x00};
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, dict, sizeof(dict), out, 64u, &n) !=
        WASMOS_ERR_ZLIB_DICTIONARY)
        return __LINE__;
    /* No single-bit flip of a stream decompresses to a wrong result: it
     * decompresses to "hello" (a header bit gzip does not check) or fails
     * with a code of the zlib domain. */
    for (uint32_t i = 0; i < sizeof(k_gzip_hello) * 8u; ++i) {
        memcpy(buf, k_gzip_hello, sizeof(k_gzip_hello));
        buf[i / 8u] ^= (uint8_t)(1u << (i % 8u));
        const int32_t rc =
            wasmos_z_decompress(WASMOS_Z_GZIP, buf, sizeof(k_gzip_hello), out, 64u, &n);
        if (rc == WASMOS_ERR_NONE && (n != 5u || memcmp(out, "hello", 5) != 0))
            return __LINE__;
        if (rc != WASMOS_ERR_NONE && rc != WASMOS_ERR_ZLIB_DATA &&
            rc != WASMOS_ERR_ZLIB_TRUNCATED && rc != WASMOS_ERR_ZLIB_NO_SPACE &&
            rc != WASMOS_ERR_ZLIB_TRAILING)
            return __LINE__;
    }
    return 0;
}

/* Bytes after the end are TRAILING one-shot; a stream ends with them
 * unconsumed. */
static int test_trailing(void) {
    uint8_t buf[sizeof(k_zlib_hello) + 3];
    memcpy(buf, k_zlib_hello, sizeof(k_zlib_hello));
    memcpy(buf + sizeof(k_zlib_hello), "abc", 3);
    uint8_t out[16];
    uint32_t n = 9u;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, buf, sizeof(buf), out, 16u, &n) !=
            WASMOS_ERR_ZLIB_TRAILING ||
        n != 0u)
        return __LINE__;
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_inflate_new(WASMOS_Z_ZLIB, &s) != 0)
        return __LINE__;
    uint32_t used = 0u, made = 0u;
    if (wasmos_z_step(s, buf, sizeof(buf), &used, out, 16u, &made, WASMOS_Z_RUN) != WASMOS_Z_END ||
        used != sizeof(k_zlib_hello) || made != 5u)
        return __LINE__;
    wasmos_z_free(s);
    return 0;
}

/* A one-shot output one byte short is NO_SPACE, the exact size fits; a
 * stream whose output ends exactly at the buffer's end, its trailer unread,
 * still completes. */
static int test_no_space(void) {
    static uint8_t back[DATA_LEN];
    uint32_t len = 0u;
    uint8_t* z = compress_all(WASMOS_Z_ZLIB, 6, g_data, DATA_LEN, &len);
    if (!z)
        return __LINE__;
    uint32_t n = 3u;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, z, len, back, DATA_LEN - 1u, &n) !=
            WASMOS_ERR_ZLIB_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, z, len, back, DATA_LEN, &n) != 0 || n != DATA_LEN)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, z, len, NULL, 0u, &n) != WASMOS_ERR_ZLIB_NO_SPACE)
        return __LINE__;
    uint8_t small[16];
    if (wasmos_z_compress(WASMOS_Z_ZLIB, 6, g_noise, 1000u, small, sizeof(small), &n) !=
            WASMOS_ERR_ZLIB_NO_SPACE ||
        n != 0u)
        return __LINE__;
    free(z);
    return 0;
}

/* NULL pointers where a value is needed, unknown formats, levels and
 * flushes, and AUTO for compression are WASMOS_INVAL. */
static int test_invalid(void) {
    uint8_t buf[64];
    uint32_t n = 0u;
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_compress(WASMOS_Z_ZLIB, 6, buf, 1u, buf, 64u, NULL) != WASMOS_INVAL ||
        wasmos_z_compress(WASMOS_Z_AUTO, 6, buf, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_compress(4u, 6, buf, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_compress(WASMOS_Z_ZLIB, 10, buf, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_compress(WASMOS_Z_ZLIB, -2, buf, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_compress(WASMOS_Z_ZLIB, 6, NULL, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_compress(WASMOS_Z_ZLIB, 6, buf, 1u, NULL, 64u, &n) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, buf, 1u, buf, 64u, NULL) != WASMOS_INVAL ||
        wasmos_z_decompress(4u, buf, 1u, buf, 64u, &n) != WASMOS_INVAL ||
        wasmos_z_decompress(WASMOS_Z_ZLIB, NULL, 1u, buf, 64u, &n) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_z_deflate_new(WASMOS_Z_AUTO, 6, &s) != WASMOS_INVAL || s != NULL ||
        wasmos_z_deflate_new(WASMOS_Z_ZLIB, 11, &s) != WASMOS_INVAL ||
        wasmos_z_deflate_new(WASMOS_Z_ZLIB, 6, NULL) != WASMOS_INVAL ||
        wasmos_z_inflate_new(9u, &s) != WASMOS_INVAL ||
        wasmos_z_inflate_new(WASMOS_Z_ZLIB, NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_z_inflate_new(WASMOS_Z_ZLIB, &s) != 0)
        return __LINE__;
    uint32_t used = 5u, made = 5u;
    if (wasmos_z_step(s, buf, 1u, &used, buf, 64u, &made, 3u) != WASMOS_INVAL || used != 0u ||
        made != 0u || wasmos_z_step(s, buf, 1u, NULL, buf, 64u, &made, 0u) != WASMOS_INVAL ||
        wasmos_z_step(s, NULL, 1u, &used, buf, 64u, &made, 0u) != WASMOS_INVAL ||
        wasmos_z_step(NULL, buf, 1u, &used, buf, 64u, &made, 0u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_z_free(s);
    wasmos_z_free(NULL);
    return 0;
}

/* Compresses `n` bytes of `src` through a stream in steps of at most `in_step`
 * input and `out_step` output bytes, with a FLUSH after the first third;
 * returns the stream's length or 0. */
static uint32_t stream_compress(uint32_t format, const uint8_t* src, uint32_t n, uint8_t* dst,
                                uint32_t cap, uint32_t in_step, uint32_t out_step) {
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_deflate_new(format, 6, &s) != 0)
        return 0u;
    uint32_t in = 0u, out = 0u;
    int32_t rc = 0;
    int flushed = 0;
    while (rc != WASMOS_Z_END) {
        const uint32_t give = n - in < in_step ? n - in : in_step;
        const uint32_t room = cap - out < out_step ? cap - out : out_step;
        uint32_t flush = WASMOS_Z_RUN;
        if (in + give == n) {
            flush = WASMOS_Z_FINISH;
        } else if (!flushed && in >= n / 3u) {
            flush = WASMOS_Z_FLUSH;
        }
        uint32_t used = 0u, made = 0u;
        rc = wasmos_z_step(s, src + in, give, &used, dst + out, room, &made, flush);
        if (rc < 0 || room == 0u) {
            wasmos_z_free(s);
            return 0u;
        }
        if (flush == WASMOS_Z_FLUSH && made < room) {
            flushed = 1;
        }
        in += used;
        out += made;
    }
    /* A step on an ended stream moves nothing. */
    uint32_t used = 1u, made = 1u;
    if (wasmos_z_step(s, src, n, &used, dst, cap, &made, WASMOS_Z_FINISH) != WASMOS_Z_END ||
        used != 0u || made != 0u)
        out = 0u;
    wasmos_z_free(s);
    return in == n ? out : 0u;
}

/* Decompresses a stream in steps of at most `in_step` and `out_step` bytes;
 * returns the decompressed length, or a negative code. */
static int64_t stream_decompress(uint32_t format, const uint8_t* src, uint32_t n, uint8_t* dst,
                                 uint32_t cap, uint32_t in_step, uint32_t out_step) {
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_inflate_new(format, &s) != 0)
        return -1;
    uint32_t in = 0u, out = 0u;
    int32_t rc = 0;
    while (rc != WASMOS_Z_END) {
        const uint32_t give = n - in < in_step ? n - in : in_step;
        const uint32_t room = cap - out < out_step ? cap - out : out_step;
        uint32_t used = 0u, made = 0u;
        rc = wasmos_z_step(s,
                           src + in,
                           give,
                           &used,
                           dst + out,
                           room,
                           &made,
                           in + give == n ? WASMOS_Z_FINISH : WASMOS_Z_RUN);
        if (rc < 0) {
            wasmos_z_free(s);
            return rc;
        }
        in += used;
        out += made;
    }
    wasmos_z_free(s);
    return out;
}

/* Streams moved a few bytes at a time, compressing and decompressing,
 * produce what the one-shot calls do. */
static int test_streams(void) {
    static uint8_t z[DATA_LEN + 1024u];
    static uint8_t back[DATA_LEN];
    const uint32_t steps[][2] = {{1u, 1u}, {7u, 5u}, {4096u, 64u}, {DATA_LEN, DATA_LEN + 1024u}};
    for (size_t f = 0; f < sizeof(k_formats) / sizeof(k_formats[0]); ++f) {
        for (size_t st = 0; st < 4; ++st) {
            /* Byte-sized steps over a shorter input keep the case quick. */
            const uint32_t n = st == 0 ? 3000u : DATA_LEN;
            const uint32_t len =
                stream_compress(k_formats[f], g_data, n, z, sizeof(z), steps[st][0], steps[st][1]);
            if (len == 0u)
                return __LINE__;
            uint32_t one = 0u;
            if (wasmos_z_decompress(k_formats[f], z, len, back, DATA_LEN, &one) != 0 || one != n ||
                memcmp(back, g_data, n) != 0)
                return __LINE__;
            memset(back, 0, n);
            if (stream_decompress(
                    k_formats[f], z, len, back, DATA_LEN, steps[st][1], steps[st][0]) !=
                    (int64_t)n ||
                memcmp(back, g_data, n) != 0)
                return __LINE__;
        }
    }
    return 0;
}

/* A stream answers a corrupt check value with DATA, keeps answering it, and
 * a compressing stream refuses another flush after FINISH. */
static int test_stream_refusals(void) {
    uint8_t buf[sizeof(k_zlib_hello)];
    memcpy(buf, k_zlib_hello, sizeof(buf));
    buf[sizeof(buf) - 2] ^= 0x10u;
    uint8_t out[16];
    if (stream_decompress(WASMOS_Z_ZLIB, buf, sizeof(buf), out, 16u, 1u, 1u) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_inflate_new(WASMOS_Z_ZLIB, &s) != 0)
        return __LINE__;
    uint32_t used = 0u, made = 0u;
    if (wasmos_z_step(s, buf, sizeof(buf), &used, out, 16u, &made, WASMOS_Z_RUN) !=
            WASMOS_ERR_ZLIB_DATA ||
        wasmos_z_step(s, buf, 1u, &used, out, 16u, &made, WASMOS_Z_RUN) != WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    wasmos_z_free(s);

    if (wasmos_z_deflate_new(WASMOS_Z_GZIP, 1, &s) != 0)
        return __LINE__;
    uint8_t tiny[4];
    if (wasmos_z_step(s, g_data, 100u, &used, tiny, sizeof(tiny), &made, WASMOS_Z_FINISH) != 0 ||
        made != sizeof(tiny))
        return __LINE__;
    if (wasmos_z_step(s, NULL, 0u, &used, tiny, sizeof(tiny), &made, WASMOS_Z_RUN) != WASMOS_INVAL)
        return __LINE__;
    wasmos_z_free(s);
    return 0;
}

/* After a FINISH step consumed all the input it was given, the stream's
 * input is closed: a later step that hands more answers WASMOS_INVAL rather
 * than 0 forever (zlib's deflate refuses input in its FINISH state with
 * Z_BUF_ERROR, which is otherwise "no progress"). */
static int test_finish_closes_input(void) {
    wasmos_z_stream_t* s = NULL;
    if (wasmos_z_deflate_new(WASMOS_Z_GZIP, 6, &s) != 0)
        return __LINE__;
    uint8_t tiny[4];
    uint32_t fed = 0u, used = 0u, made = 0u;
    int32_t rc = 0;
    /* Hand all 4096 bytes with FINISH into a 4-byte output, until consumed. */
    for (int i = 0; i < 100000 && fed < 4096u; ++i) {
        rc = wasmos_z_step(
            s, g_noise + fed, 4096u - fed, &used, tiny, sizeof(tiny), &made, WASMOS_Z_FINISH);
        if (rc != 0)
            return __LINE__;
        fed += used;
    }
    if (fed != 4096u)
        return __LINE__;
    if (wasmos_z_step(s, g_noise, 10u, &used, tiny, sizeof(tiny), &made, WASMOS_Z_FINISH) !=
            WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    /* Without new input the stream finishes as before. */
    for (int i = 0; i < 100000 && rc == 0; ++i)
        rc = wasmos_z_step(s, NULL, 0u, &used, tiny, sizeof(tiny), &made, WASMOS_Z_FINISH);
    if (rc != WASMOS_Z_END)
        return __LINE__;
    wasmos_z_free(s);
    return 0;
}

/* A gzip file of several members (RFC 1952 2.2; pigz, bgzip, `cat a.gz
 * b.gz`) decompresses to the members' contents in order, as WASMOS_Z_GZIP
 * and as WASMOS_Z_AUTO, one-shot and streamed; bytes after a member that do
 * not start one are TRAILING, a member cut short TRUNCATED. zlib and raw
 * deflate have no members: what follows their end stays TRAILING. */
static int test_gzip_members(void) {
    uint8_t world[64];
    uint32_t wlen = 0u;
    if (wasmos_z_compress(
            WASMOS_Z_GZIP, 9, (const uint8_t*)"world", 5u, world, sizeof(world), &wlen) != 0)
        return __LINE__;
    uint8_t two[sizeof(k_gzip_hello) + 64u + 8u];
    const uint32_t hl = (uint32_t)sizeof(k_gzip_hello);
    memcpy(two, k_gzip_hello, hl);
    memcpy(two + hl, world, wlen);
    const uint32_t tl = hl + wlen;
    uint8_t out[32];
    uint32_t n = 0u;
    const uint32_t formats[] = {WASMOS_Z_GZIP, WASMOS_Z_AUTO};
    for (int f = 0; f < 2; ++f) {
        memset(out, 0, sizeof(out));
        if (wasmos_z_decompress(formats[f], two, tl, out, sizeof(out), &n) != 0 || n != 10u ||
            memcmp(out, "helloworld", 10u) != 0)
            return __LINE__;
        /* The second member's content does not fit. */
        if (wasmos_z_decompress(formats[f], two, tl, out, 5u, &n) != WASMOS_ERR_ZLIB_NO_SPACE)
            return __LINE__;
        if (wasmos_z_decompress(formats[f], two, tl, out, 10u, &n) != 0 || n != 10u)
            return __LINE__;
        /* Every cut inside the second member is TRUNCATED. */
        for (uint32_t cut = hl + 1u; cut < tl; ++cut) {
            if (wasmos_z_decompress(formats[f], two, cut, out, sizeof(out), &n) !=
                WASMOS_ERR_ZLIB_TRUNCATED) {
                fprintf(stderr, "format %u cut %u\n", formats[f], cut);
                return __LINE__;
            }
        }
        memset(out, 0, sizeof(out));
        if (stream_decompress(formats[f], two, tl, out, sizeof(out), 1u, 1u) != 10 ||
            memcmp(out, "helloworld", 10u) != 0)
            return __LINE__;
        if (stream_decompress(formats[f], two, tl, out, sizeof(out), tl, 32u) != 10)
            return __LINE__;
    }
    /* A member, then bytes that start no member. */
    memcpy(two + hl, "junk", 4u);
    if (wasmos_z_decompress(WASMOS_Z_GZIP, two, hl + 4u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZLIB_TRAILING)
        return __LINE__;
    /* A member, then a second whose header is cut after its first byte. */
    two[hl] = 0x1fu;
    if (wasmos_z_decompress(WASMOS_Z_GZIP, two, hl + 1u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZLIB_TRUNCATED)
        return __LINE__;
    /* A member, then the gzip magic and a header no member has (CM 7). */
    memcpy(two + hl, "\x1f\x8b\x07\x00\x00\x00\x00\x00\x00\xff", 10u);
    if (wasmos_z_decompress(WASMOS_Z_GZIP, two, hl + 10u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZLIB_DATA)
        return __LINE__;
    /* A stream ends after the last member: following bytes stay unconsumed. */
    memcpy(two + hl, world, wlen);
    memcpy(two + tl, "junk", 4u);
    wasmos_z_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    if (wasmos_z_inflate_new(WASMOS_Z_GZIP, &s) != 0)
        return __LINE__;
    if (wasmos_z_step(s, two, tl + 4u, &used, out, sizeof(out), &made, WASMOS_Z_RUN) !=
            WASMOS_Z_END ||
        used != tl || made != 10u)
        return __LINE__;
    wasmos_z_free(s);
    /* A member that ends a RUN step: the stream waits for what follows. */
    if (wasmos_z_inflate_new(WASMOS_Z_GZIP, &s) != 0)
        return __LINE__;
    if (wasmos_z_step(s, two, hl, &used, out, sizeof(out), &made, WASMOS_Z_RUN) != 0 ||
        used != hl || made != 5u)
        return __LINE__;
    if (wasmos_z_step(s, two + hl, wlen, &used, out, sizeof(out), &made, WASMOS_Z_RUN) != 0 ||
        used != wlen || made != 5u)
        return __LINE__;
    if (wasmos_z_step(s, NULL, 0u, &used, out, sizeof(out), &made, WASMOS_Z_FINISH) !=
            WASMOS_Z_END ||
        made != 0u)
        return __LINE__;
    wasmos_z_free(s);
    /* zlib streams have no members. */
    uint8_t zz[2u * sizeof(k_zlib_hello)];
    memcpy(zz, k_zlib_hello, sizeof(k_zlib_hello));
    memcpy(zz + sizeof(k_zlib_hello), k_zlib_hello, sizeof(k_zlib_hello));
    if (wasmos_z_decompress(WASMOS_Z_ZLIB, zz, sizeof(zz), out, sizeof(out), &n) !=
            WASMOS_ERR_ZLIB_TRAILING ||
        wasmos_z_decompress(WASMOS_Z_AUTO, zz, sizeof(zz), out, sizeof(out), &n) !=
            WASMOS_ERR_ZLIB_TRAILING)
        return __LINE__;
    return 0;
}

int main(void) {
    fill();
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_round_trip),
        WASMOS_TEST_CASE(test_empty),
        WASMOS_TEST_CASE(test_reference_interop),
        WASMOS_TEST_CASE(test_checksums),
        WASMOS_TEST_CASE(test_bound),
        WASMOS_TEST_CASE(test_every_truncation),
        WASMOS_TEST_CASE(test_corrupt),
        WASMOS_TEST_CASE(test_trailing),
        WASMOS_TEST_CASE(test_no_space),
        WASMOS_TEST_CASE(test_invalid),
        WASMOS_TEST_CASE(test_streams),
        WASMOS_TEST_CASE(test_stream_refusals),
        WASMOS_TEST_CASE(test_finish_closes_input),
        WASMOS_TEST_CASE(test_gzip_members),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
