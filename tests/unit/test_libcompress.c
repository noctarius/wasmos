/* Host unit test for libcompress (src/libcompress/include/wasmos/libcompress.h),
 * the method-agnostic compression and zip archive API libcompress.wlp
 * exports to every language.
 *
 * These cases pin the header's contract: a round trip of every method the
 * build carries, one-shot and in small stream steps; detection of every
 * magic, of every proper prefix of one, and of input that begins none; the
 * packed code of each refusal -- truncated, corrupt and trailing input, a
 * short output buffer, a method the build does not carry, the stream
 * sequencing rules; zip archives of mixed methods, ZIP64 archives, and the
 * defenses of the zip reader: an encrypted entry refused, a central
 * directory cut short or miscounted, a CRC or size that does not match, an
 * entry that yields more than it declares (a zip bomb), names that would
 * escape the extraction directory (zip slip); and the memory limit, observed
 * through the allocator the codecs are compiled with here, for hostile zstd
 * windows, xz and LZMA dictionaries and bzip2 blocks, in a stream and inside
 * a zip.
 *
 * The suite is compiled twice (tests/unit/BUILD.py): with every codec, and
 * with deflate alone (LIBCOMPRESS_TEST_ZLIB_ONLY), the build with
 * WASMOS_LIB_ZSTD, _BZIP2 and _LZMA off. Cases that need a method skip it
 * when wasmos_compress_methods() says the build lacks it, and the zlib-only
 * build checks that each such method is UNSUPPORTED_METHOD instead. */
#define _GNU_SOURCE 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/libcompress.h"
#include "wasmos/libz.h"

#define DATA_LEN 70000u

/* ---- the recording allocator ------------------------------------------------
 * The codecs (libzstd.c, libbz2.c, liblzma.c and libcompress's .lzma coders)
 * allocate through this pair here (tests/unit/BUILD.py): it records the
 * largest single allocation and the peak of the bytes live at once since a
 * case reset them. Each block carries its size in a header of ALLOC_HEADER
 * bytes, which keeps the caller's pointer 16-byte aligned. */
#define ALLOC_HEADER 16u
static size_t g_largest_alloc;
static size_t g_live;
static size_t g_peak_live;
/* Allocations larger than this fail (SIZE_MAX: none do). */
static size_t g_alloc_cap = SIZE_MAX;

void* test_cmp_malloc(size_t size);
void test_cmp_free(void* ptr);

void* test_cmp_malloc(size_t size) {
    if (size > g_largest_alloc)
        g_largest_alloc = size;
    if (size > g_alloc_cap)
        return NULL;
    unsigned char* p = (unsigned char*)malloc(size + ALLOC_HEADER);
    if (!p)
        return NULL;
    memcpy(p, &size, sizeof(size));
    g_live += size;
    if (g_live > g_peak_live)
        g_peak_live = g_live;
    return p + ALLOC_HEADER;
}

void test_cmp_free(void* ptr) {
    if (!ptr)
        return;
    unsigned char* p = (unsigned char*)ptr - ALLOC_HEADER;
    size_t size;
    memcpy(&size, p, sizeof(size));
    g_live -= size;
    free(p);
}

/* Starts recording a case's allocations; alloc_peak is the peak since, over
 * what was live at the reset. */
static size_t g_live_at_reset;
static void alloc_reset(void) {
    g_largest_alloc = 0u;
    g_peak_live = g_live;
    g_live_at_reset = g_live;
}
static size_t alloc_peak(void) {
    return g_peak_live - g_live_at_reset;
}

/* ---- data ------------------------------------------------------------------- */

/* A text-like buffer: runs and repeats that compress, with bytes of an LCG
 * between them that do not. */
static uint8_t g_data[DATA_LEN];

static void fill(void) {
    uint32_t x = 12345u;
    for (uint32_t i = 0; i < DATA_LEN; ++i) {
        x = x * 1103515245u + 12345u;
        g_data[i] =
            (i % 97u) < 60u ? (uint8_t)("wasmos libcompress "[i % 19u]) : (uint8_t)(x >> 16);
    }
}

static int carried(uint32_t method) {
    return (wasmos_compress_methods() & (1u << method)) != 0u;
}

static const uint32_t k_methods[] = {
    WASMOS_COMPRESS_DEFLATE,
    WASMOS_COMPRESS_ZLIB,
    WASMOS_COMPRESS_GZIP,
    WASMOS_COMPRESS_ZSTD,
    WASMOS_COMPRESS_BZIP2,
    WASMOS_COMPRESS_XZ,
    WASMOS_COMPRESS_LZMA,
};
#define METHOD_COUNT (sizeof(k_methods) / sizeof(k_methods[0]))

/* A level of each method other than its default. */
static int32_t other_level(uint32_t method) {
    switch (method) {
    case WASMOS_COMPRESS_ZSTD:
        return 19;
    case WASMOS_COMPRESS_BZIP2:
        return 1;
    case WASMOS_COMPRESS_XZ:
    case WASMOS_COMPRESS_LZMA:
        return 0;
    default:
        return 1;
    }
}

/* Compresses `n` bytes at `src` with the one-shot call into a malloc'd
 * buffer; returns it with its length in *len, or NULL. */
static uint8_t* compress_all(uint32_t method, int32_t level, const uint8_t* src, uint32_t n,
                             uint32_t* len) {
    uint32_t cap = wasmos_compress_bound(method, n);
    if (cap == 0u)
        cap = n + n / 2u + 4096u; /* .lzma: no bound, ample for this data */
    uint8_t* out = (uint8_t*)malloc(cap);
    if (!out || wasmos_compress_compress(method, level, src, n, out, cap, len) != WASMOS_ERR_NONE) {
        free(out);
        return NULL;
    }
    return out;
}

/* Runs a stream over `src` in steps of at most `in_step` input and
 * `out_step` output bytes, RUN until the input is all handed in, then
 * FINISH; the output goes to `dst` (`cap` bytes), its size to *out_len.
 * Returns the last step's answer: WASMOS_COMPRESS_END on success. */
static int32_t stream_run(wasmos_compress_stream_t* s, const uint8_t* src, uint32_t n, uint8_t* dst,
                          uint32_t cap, uint32_t in_step, uint32_t out_step, uint32_t* out_len) {
    uint32_t in = 0u, out = 0u;
    int32_t rc = WASMOS_ERR_NONE;
    for (uint32_t guard = 0; guard < 10000000u; ++guard) {
        uint32_t give = n - in < in_step ? n - in : in_step;
        uint32_t room = cap - out < out_step ? cap - out : out_step;
        /* FINISH covers what is left, as the stream rules ask. */
        uint32_t mode = in + give == n ? WASMOS_COMPRESS_FINISH : WASMOS_COMPRESS_RUN;
        if (mode == WASMOS_COMPRESS_FINISH)
            give = n - in;
        uint32_t c = 0u, p = 0u;
        rc = wasmos_compress_step(s, src + in, give, &c, dst + out, room, &p, mode);
        in += c;
        out += p;
        if (rc != WASMOS_ERR_NONE)
            break;
        if (c == 0u && p == 0u && room == 0u)
            break; /* dst full */
    }
    *out_len = out;
    return rc;
}

/* ---- streams and one-shot calls -------------------------------------------- */

/* The methods mask: deflate, zlib and gzip always, and the rest as built. */
static int test_methods(void) {
    const uint32_t base = (1u << WASMOS_COMPRESS_DEFLATE) | (1u << WASMOS_COMPRESS_ZLIB) |
                          (1u << WASMOS_COMPRESS_GZIP);
    const uint32_t all = base | (1u << WASMOS_COMPRESS_ZSTD) | (1u << WASMOS_COMPRESS_BZIP2) |
                         (1u << WASMOS_COMPRESS_XZ) | (1u << WASMOS_COMPRESS_LZMA);
#ifdef LIBCOMPRESS_TEST_ZLIB_ONLY
    if (wasmos_compress_methods() != base)
        return __LINE__;
#else
    if (wasmos_compress_methods() != all)
        return __LINE__;
#endif
    (void)all;
    return 0;
}

/* Every carried method round-trips at its default level and another, one
 * shot and streamed in small steps both ways, and through AUTO where it has
 * a magic. */
static int test_round_trip(void) {
    static uint8_t back[DATA_LEN + 1u];
    for (size_t m = 0; m < METHOD_COUNT; ++m) {
        uint32_t method = k_methods[m];
        if (!carried(method))
            continue;
        const int32_t levels[] = {WASMOS_COMPRESS_LEVEL_DEFAULT, other_level(method)};
        for (size_t l = 0; l < 2u; ++l) {
            uint32_t zlen = 0u, n = 0u;
            uint8_t* z = compress_all(method, levels[l], g_data, DATA_LEN, &zlen);
            if (!z || zlen >= DATA_LEN)
                return __LINE__;
            if (wasmos_compress_decompress(method, z, zlen, back, DATA_LEN, &n) !=
                    WASMOS_ERR_NONE ||
                n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
                return __LINE__;
            int32_t detected = wasmos_compress_detect(z, zlen);
            if (method == WASMOS_COMPRESS_DEFLATE || method == WASMOS_COMPRESS_LZMA) {
                if (detected >= 0)
                    return __LINE__;
            } else {
                if (detected != (int32_t)method)
                    return __LINE__;
                n = 0u;
                if (wasmos_compress_decompress(WASMOS_COMPRESS_AUTO, z, zlen, back, DATA_LEN, &n) !=
                        WASMOS_ERR_NONE ||
                    n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
                    return __LINE__;
            }
            /* Streamed decode in 7-byte input and 1000-byte output steps. */
            wasmos_compress_stream_t* s = NULL;
            uint32_t dm = l == 1u && detected >= 0 ? WASMOS_COMPRESS_AUTO : method;
            if (wasmos_compress_new(dm, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_ERR_NONE)
                return __LINE__;
            if (stream_run(s, z, zlen, back, sizeof(back), 7u, 1000u, &n) != WASMOS_COMPRESS_END ||
                n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
                return __LINE__;
            uint32_t got = 99u;
            if (wasmos_compress_method(s, &got) != WASMOS_ERR_NONE || got != method)
                return __LINE__;
            wasmos_compress_free(s);
            free(z);

            /* Streamed encode in 1000-byte input and 13-byte output steps. */
            static uint8_t enc[DATA_LEN * 2u];
            if (wasmos_compress_new(method, WASMOS_COMPRESS_ENCODE, levels[l], &s) !=
                WASMOS_ERR_NONE)
                return __LINE__;
            if (stream_run(s, g_data, DATA_LEN, enc, sizeof(enc), 1000u, 13u, &zlen) !=
                WASMOS_COMPRESS_END)
                return __LINE__;
            wasmos_compress_free(s);
            if (wasmos_compress_decompress(method, enc, zlen, back, DATA_LEN, &n) !=
                    WASMOS_ERR_NONE ||
                n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
                return __LINE__;
        }
        /* An empty input round-trips too. */
        uint32_t zlen = 0u, n = 7u;
        uint8_t* z = compress_all(method, WASMOS_COMPRESS_LEVEL_DEFAULT, NULL, 0u, &zlen);
        if (!z || wasmos_compress_decompress(method, z, zlen, back, 0u, &n) != WASMOS_ERR_NONE ||
            n != 0u)
            return __LINE__;
        free(z);
    }
    return 0;
}

/* Detection: every magic, every proper prefix of one (TRUNCATED), and bytes
 * that begin none (UNKNOWN_FORMAT), also through an AUTO stream. */
static int test_detect(void) {
    static const struct {
        uint8_t bytes[6];
        uint32_t len;
        int32_t method;
    } k_magics[] = {
        {{0x1f, 0x8b}, 2u, WASMOS_COMPRESS_GZIP},
        {{0x28, 0xb5, 0x2f, 0xfd}, 4u, WASMOS_COMPRESS_ZSTD},
        {{0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00}, 6u, WASMOS_COMPRESS_XZ},
        {{'B', 'Z', 'h', '1'}, 4u, WASMOS_COMPRESS_BZIP2},
        {{'B', 'Z', 'h', '9'}, 4u, WASMOS_COMPRESS_BZIP2},
        {{0x78, 0x9c}, 2u, WASMOS_COMPRESS_ZLIB},
        {{0x78, 0x01}, 2u, WASMOS_COMPRESS_ZLIB},
        {{0x08, 0x1d}, 2u, WASMOS_COMPRESS_ZLIB}, /* CINFO 0, FCHECK 29 */
    };
    for (size_t i = 0; i < sizeof(k_magics) / sizeof(k_magics[0]); ++i) {
        if (wasmos_compress_detect(k_magics[i].bytes, k_magics[i].len) != k_magics[i].method)
            return __LINE__;
        for (uint32_t cut = 0; cut < k_magics[i].len; ++cut) {
            if (wasmos_compress_detect(k_magics[i].bytes, cut) != WASMOS_ERR_COMPRESS_TRUNCATED)
                return __LINE__;
        }
    }
    static const struct {
        const char* bytes;
        uint32_t len;
    } k_none[] = {
        {"hello", 5u},
        {"BZh0", 4u},
        {"BZx", 3u},
        {"\x1f\x8c", 2u},
        {"\x78\x9d", 2u}, /* zlib CM but FCHECK wrong */
        {"\x88\x1d", 2u}, /* CINFO 8 */
        {"PK\x03\x04", 4u},
    };
    for (size_t i = 0; i < sizeof(k_none) / sizeof(k_none[0]); ++i) {
        if (wasmos_compress_detect((const uint8_t*)k_none[i].bytes, k_none[i].len) !=
            WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT)
            return __LINE__;
    }
    if (wasmos_compress_detect(NULL, 3u) != WASMOS_INVAL)
        return __LINE__;

    /* An AUTO stream: unknown bytes, and a prefix FINISHed. */
    static uint8_t out[64];
    uint32_t c = 0u, p = 0u;
    wasmos_compress_stream_t* s = NULL;
    if (wasmos_compress_new(WASMOS_COMPRESS_AUTO, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_compress_step(
            s, (const uint8_t*)"hello world", 11u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_RUN) !=
            WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT ||
        p != 0u)
        return __LINE__;
    /* Sticky. */
    if (wasmos_compress_step(
            s, (const uint8_t*)"x", 1u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_RUN) !=
            WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT ||
        c != 0u)
        return __LINE__;
    wasmos_compress_free(s);
    if (wasmos_compress_new(WASMOS_COMPRESS_AUTO, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t method = 99u;
    if (wasmos_compress_step(
            s, (const uint8_t*)"\x28\xb5", 2u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_RUN) !=
            WASMOS_ERR_NONE ||
        c != 2u || wasmos_compress_method(s, &method) != WASMOS_ERR_NONE ||
        method != WASMOS_COMPRESS_AUTO)
        return __LINE__;
    if (wasmos_compress_step(s, NULL, 0u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_FINISH) !=
        WASMOS_ERR_COMPRESS_TRUNCATED)
        return __LINE__;
    wasmos_compress_free(s);
    /* AUTO is decode only. */
    if (wasmos_compress_new(WASMOS_COMPRESS_AUTO, WASMOS_COMPRESS_ENCODE, 0, &s) != WASMOS_INVAL ||
        s != NULL)
        return __LINE__;
    return 0;
}

/* A method the build does not carry is UNSUPPORTED_METHOD from every entry
 * point, never another code. */
static int test_unsupported_methods(void) {
    static uint8_t out[256];
    static const uint8_t k_xz_magic[] = {0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04};
    static const uint8_t k_zstd_magic[] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0x00};
    static const uint8_t k_bz2_magic[] = {'B', 'Z', 'h', '9', '1', 'A', 'Y'};
    for (size_t m = 0; m < METHOD_COUNT; ++m) {
        uint32_t method = k_methods[m];
        if (carried(method))
            continue;
        wasmos_compress_stream_t* s = NULL;
        uint32_t n = 7u;
        if (wasmos_compress_new(method, WASMOS_COMPRESS_DECODE, 0, &s) !=
                WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD ||
            s != NULL)
            return __LINE__;
        if (wasmos_compress_new(
                method, WASMOS_COMPRESS_ENCODE, WASMOS_COMPRESS_LEVEL_DEFAULT, &s) !=
            WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
            return __LINE__;
        if (wasmos_compress_compress(
                method, WASMOS_COMPRESS_LEVEL_DEFAULT, g_data, 100u, out, sizeof(out), &n) !=
                WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD ||
            n != 0u)
            return __LINE__;
        if (wasmos_compress_decompress(method, g_data, 100u, out, sizeof(out), &n) !=
            WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
            return __LINE__;
        if (wasmos_compress_bound(method, 100u) != 0u)
            return __LINE__;
        const uint8_t* magic = method == WASMOS_COMPRESS_ZSTD    ? k_zstd_magic
                               : method == WASMOS_COMPRESS_BZIP2 ? k_bz2_magic
                                                                 : k_xz_magic;
        uint32_t magic_len = method == WASMOS_COMPRESS_ZSTD    ? sizeof(k_zstd_magic)
                             : method == WASMOS_COMPRESS_BZIP2 ? sizeof(k_bz2_magic)
                                                               : sizeof(k_xz_magic);
        if (method != WASMOS_COMPRESS_LZMA &&
            wasmos_compress_decompress(
                WASMOS_COMPRESS_AUTO, magic, magic_len, out, sizeof(out), &n) !=
                WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
            return __LINE__;
    }
    /* Not a method at all. */
    wasmos_compress_stream_t* s = NULL;
    if (wasmos_compress_new(9u, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_INVAL ||
        wasmos_compress_new(8u, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_INVAL)
        return __LINE__;
    return 0;
}

/* One-shot refusals: every truncation, a corrupt byte, a short buffer and
 * trailing bytes, for every carried method. */
static int test_one_shot_refusals(void) {
    static uint8_t back[DATA_LEN + 64u];
    static uint8_t buf[DATA_LEN];
    const uint32_t small = 3000u;
    for (size_t m = 0; m < METHOD_COUNT; ++m) {
        uint32_t method = k_methods[m];
        if (!carried(method))
            continue;
        uint32_t zlen = 0u, n = 0u;
        uint8_t* z = compress_all(method, WASMOS_COMPRESS_LEVEL_DEFAULT, g_data, small, &zlen);
        if (!z)
            return __LINE__;
        for (uint32_t cut = 0; cut < zlen; ++cut) {
            n = 7u;
            int32_t rc = wasmos_compress_decompress(method, z, cut, back, sizeof(back), &n);
            if (rc >= 0 || n != 0u)
                return __LINE__;
            /* A cut stream is TRUNCATED; a cut inside the .lzma header or
             * the zlib/gzip trailer may read as DATA. */
            if (rc != WASMOS_ERR_COMPRESS_TRUNCATED && rc != WASMOS_ERR_COMPRESS_DATA)
                return __LINE__;
        }
        if (wasmos_compress_decompress(method, z, zlen, back, small - 1u, &n) !=
                WASMOS_ERR_COMPRESS_NO_SPACE ||
            n != 0u)
            return __LINE__;
        if (wasmos_compress_decompress(method, z, zlen, back, small, &n) != WASMOS_ERR_NONE ||
            n != small)
            return __LINE__;
        /* Trailing bytes that begin no further stream; for zstd every byte
         * begins a frame (skippable frames included), so a lone byte is a
         * frame cut short and four that are no magic are DATA. */
        memcpy(buf, z, zlen);
        memcpy(buf + zlen, "ZZZZ", 4u);
        if (method == WASMOS_COMPRESS_ZSTD) {
            if (wasmos_compress_decompress(method, buf, zlen + 1u, back, sizeof(back), &n) !=
                    WASMOS_ERR_COMPRESS_TRUNCATED ||
                wasmos_compress_decompress(method, buf, zlen + 4u, back, sizeof(back), &n) !=
                    WASMOS_ERR_COMPRESS_DATA)
                return __LINE__;
        } else if (wasmos_compress_decompress(method, buf, zlen + 1u, back, sizeof(back), &n) !=
                   WASMOS_ERR_COMPRESS_TRAILING) {
            return __LINE__;
        }
        /* A flipped byte in the middle: DATA, or a size that no longer fits.
         * Raw deflate and .lzma carry no check value, so a flip there may
         * decode to other bytes. */
        memcpy(buf, z, zlen);
        buf[zlen / 2u] ^= 0x55u;
        int32_t rc = wasmos_compress_decompress(method, buf, zlen, back, sizeof(back), &n);
        int unchecked = method == WASMOS_COMPRESS_DEFLATE || method == WASMOS_COMPRESS_LZMA;
        if (rc != WASMOS_ERR_COMPRESS_DATA && rc != WASMOS_ERR_COMPRESS_TRUNCATED &&
            rc != WASMOS_ERR_COMPRESS_TRAILING && !(unchecked && rc >= 0))
            return __LINE__;
        free(z);
        /* A short compression buffer. */
        if (wasmos_compress_compress(
                method, WASMOS_COMPRESS_LEVEL_DEFAULT, g_data, DATA_LEN, buf, 16u, &n) !=
                WASMOS_ERR_COMPRESS_NO_SPACE ||
            n != 0u)
            return __LINE__;
    }
    /* Invalid arguments. */
    uint32_t n = 0u;
    if (wasmos_compress_decompress(WASMOS_COMPRESS_GZIP, NULL, 4u, back, 4u, &n) != WASMOS_INVAL ||
        wasmos_compress_compress(WASMOS_COMPRESS_GZIP, 10, g_data, 4u, buf, sizeof(buf), &n) !=
            WASMOS_INVAL ||
        wasmos_compress_compress(WASMOS_COMPRESS_AUTO,
                                 WASMOS_COMPRESS_LEVEL_DEFAULT,
                                 g_data,
                                 4u,
                                 buf,
                                 sizeof(buf),
                                 &n) != WASMOS_INVAL ||
        wasmos_compress_decompress(WASMOS_COMPRESS_GZIP, g_data, 4u, back, 4u, NULL) !=
            WASMOS_INVAL)
        return __LINE__;
    return 0;
}

/* Stream sequencing: limits only on an unstepped decoder, .lzma has no
 * flush, FINISH covers its input. */
static int test_stream_rules(void) {
    static uint8_t out[4096];
    uint32_t c = 0u, p = 0u;
    wasmos_compress_stream_t* s = NULL;
    if (wasmos_compress_new(
            WASMOS_COMPRESS_GZIP, WASMOS_COMPRESS_ENCODE, WASMOS_COMPRESS_LEVEL_DEFAULT, &s) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_compress_set_limit(s, WASMOS_COMPRESS_LIMIT_MIN) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_compress_step(s, g_data, 10u, &c, out, sizeof(out), &p, 3u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_compress_free(s);
    if (wasmos_compress_new(WASMOS_COMPRESS_GZIP, WASMOS_COMPRESS_DECODE, 0, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_compress_set_limit(s, WASMOS_COMPRESS_LIMIT_MIN - 1u) != WASMOS_INVAL ||
        wasmos_compress_set_limit(s, WASMOS_COMPRESS_LIMIT_MIN) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_compress_step(
            s, (const uint8_t*)"\x1f", 1u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_RUN) !=
            WASMOS_ERR_NONE ||
        wasmos_compress_set_limit(s, 64u << 20) != WASMOS_INVAL)
        return __LINE__;
    wasmos_compress_free(s);
    wasmos_compress_free(NULL);
    if (carried(WASMOS_COMPRESS_LZMA)) {
        if (wasmos_compress_new(WASMOS_COMPRESS_LZMA, WASMOS_COMPRESS_ENCODE, 0, &s) !=
            WASMOS_ERR_NONE)
            return __LINE__;
        if (wasmos_compress_step(s, g_data, 10u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_FLUSH) !=
                WASMOS_INVAL ||
            c != 0u || p != 0u)
            return __LINE__;
        if (wasmos_compress_step(s, g_data, 10u, &c, out, 4u, &p, WASMOS_COMPRESS_FINISH) !=
            WASMOS_ERR_NONE)
            return __LINE__;
        /* FINISH then covers what is left of those 10 bytes, exactly. */
        if (wasmos_compress_step(
                s, g_data, 20u, &c, out, sizeof(out), &p, WASMOS_COMPRESS_FINISH) != WASMOS_INVAL)
            return __LINE__;
        wasmos_compress_free(s);
        if (wasmos_compress_new(WASMOS_COMPRESS_LZMA, WASMOS_COMPRESS_ENCODE, 10, &s) !=
            WASMOS_INVAL)
            return __LINE__;
    }
    return 0;
}

#ifdef LC_ZIP_MEM_MAX
/* A writing archive that would pass the cap on archives assembled in memory
 * (4 GiB; this build's LC_ZIP_MEM_MAX) answers TOO_LARGE -- nothing failed
 * to allocate -- and is spent. */
static int test_zip_mem_cap(void) {
    static uint8_t chunk[1u << 20];
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_create(&zip) != WASMOS_ERR_NONE)
        return __LINE__;
    int32_t rc = WASMOS_ERR_NONE;
    uint32_t added = 0u;
    while (rc == WASMOS_ERR_NONE && added <= LC_ZIP_MEM_MAX / sizeof(chunk)) {
        char name[16];
        int n = snprintf(name, sizeof(name), "e%u", added);
        rc = wasmos_compress_zip_add(
            zip, name, (uint32_t)n, chunk, sizeof(chunk), WASMOS_COMPRESS_ZIP_STORE, 0, 0);
        if (rc == WASMOS_ERR_NONE)
            ++added;
    }
    if (rc != WASMOS_ERR_COMPRESS_TOO_LARGE || added != LC_ZIP_MEM_MAX / sizeof(chunk) - 1u)
        return __LINE__;
    if (wasmos_compress_zip_add(zip, "x", 1u, chunk, 1u, WASMOS_COMPRESS_ZIP_STORE, 0, 0) !=
            WASMOS_ERR_COMPRESS_TOO_LARGE ||
        wasmos_compress_zip_finish(zip) != WASMOS_ERR_COMPRESS_TOO_LARGE)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    return 0;
}
#endif

/* The FLUSH and FINISH coverage rules of libcompress.h, for every encoder
 * this build carries: a step that hands more than FINISH covers, or less
 * than a pending FLUSH covers, or passes another mode after FINISH, answers
 * WASMOS_INVAL, moves nothing and leaves the stream usable -- whatever the
 * codec library below would make of it -- and the stream then compresses
 * exactly the covered input. */
#define SEQ_LEN (512u << 10)
#define SEQ_EXTRA (448u << 10)
static uint8_t g_seq[SEQ_LEN + SEQ_EXTRA];
static uint8_t g_seq_z[SEQ_LEN + SEQ_EXTRA];
static uint8_t g_seq_back[SEQ_LEN + SEQ_EXTRA + 1u];

static void seq_fill(void) {
    for (uint32_t i = 0; i < sizeof(g_seq); ++i)
        g_seq[i] = g_data[i % DATA_LEN] ^ (uint8_t)(i / DATA_LEN);
}

/* Decodes g_seq_z[0, zlen) whole and compares it with g_seq[0, len). */
static int seq_check(uint32_t method, uint32_t zlen, uint32_t len) {
    uint32_t n = 0u;
    return wasmos_compress_decompress(method, g_seq_z, zlen, g_seq_back, sizeof(g_seq_back), &n) ==
               WASMOS_ERR_NONE &&
           n == len && memcmp(g_seq_back, g_seq, len) == 0;
}

/* FINISH over SEQ_LEN bytes into 16-byte outputs. */
static int seq_finish(uint32_t method) {
    wasmos_compress_stream_t* s = NULL;
    if (wasmos_compress_new(method, WASMOS_COMPRESS_ENCODE, WASMOS_COMPRESS_LEVEL_DEFAULT, &s) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t in = 0u, out = 0u, c = 0u, p = 0u;
    int32_t rc =
        wasmos_compress_step(s, g_seq, SEQ_LEN, &c, g_seq_z, 16u, &p, WASMOS_COMPRESS_FINISH);
    in += c;
    out += p;
    if (rc != WASMOS_ERR_NONE)
        return __LINE__;
    /* More than the covered input, then less (when any is left), then RUN
     * and FLUSH: each refused, nothing moved. */
    if (wasmos_compress_step(s,
                             g_seq + in,
                             SEQ_LEN + SEQ_EXTRA - in,
                             &c,
                             g_seq_z + out,
                             16u,
                             &p,
                             WASMOS_COMPRESS_FINISH) != WASMOS_INVAL ||
        c != 0u || p != 0u)
        return __LINE__;
    if (in < SEQ_LEN && (wasmos_compress_step(s,
                                              g_seq + in,
                                              SEQ_LEN - in - 1u,
                                              &c,
                                              g_seq_z + out,
                                              16u,
                                              &p,
                                              WASMOS_COMPRESS_FINISH) != WASMOS_INVAL ||
                         c != 0u || p != 0u))
        return __LINE__;
    if (wasmos_compress_step(
            s, g_seq + in, SEQ_LEN - in, &c, g_seq_z + out, 16u, &p, WASMOS_COMPRESS_RUN) !=
            WASMOS_INVAL ||
        c != 0u || p != 0u ||
        wasmos_compress_step(
            s, g_seq + in, SEQ_LEN - in, &c, g_seq_z + out, 16u, &p, WASMOS_COMPRESS_FLUSH) !=
            WASMOS_INVAL ||
        c != 0u || p != 0u)
        return __LINE__;
    while (rc != WASMOS_COMPRESS_END) {
        uint32_t room = sizeof(g_seq_z) - out < 4096u ? sizeof(g_seq_z) - out : 4096u;
        rc = wasmos_compress_step(
            s, g_seq + in, SEQ_LEN - in, &c, g_seq_z + out, room, &p, WASMOS_COMPRESS_FINISH);
        in += c;
        out += p;
        if (rc != WASMOS_ERR_NONE && rc != WASMOS_COMPRESS_END)
            return __LINE__;
    }
    wasmos_compress_free(s);
    if (in != SEQ_LEN || !seq_check(method, out, SEQ_LEN))
        return __LINE__;
    return 0;
}

/* FLUSH over SEQ_LEN bytes into 16-byte outputs, then FINISH. */
static int seq_flush(uint32_t method) {
    wasmos_compress_stream_t* s = NULL;
    if (wasmos_compress_new(method, WASMOS_COMPRESS_ENCODE, WASMOS_COMPRESS_LEVEL_DEFAULT, &s) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t in = 0u, out = 0u, c = 0u, p = 0u;
    int32_t rc =
        wasmos_compress_step(s, g_seq, SEQ_LEN, &c, g_seq_z, 16u, &p, WASMOS_COMPRESS_FLUSH);
    in += c;
    out += p;
    if (method == WASMOS_COMPRESS_LZMA) {
        /* .lzma has no flush. */
        wasmos_compress_free(s);
        return rc == WASMOS_INVAL && c == 0u && p == 0u ? 0 : __LINE__;
    }
    if (rc != WASMOS_ERR_NONE || p != 16u)
        return __LINE__;
    /* Less than the covered input, while any of it is left: refused. */
    if (in < SEQ_LEN &&
        (wasmos_compress_step(
             s, g_seq + in, SEQ_LEN - in - 1u, &c, g_seq_z + out, 16u, &p, WASMOS_COMPRESS_RUN) !=
             WASMOS_INVAL ||
         c != 0u || p != 0u))
        return __LINE__;
    /* RUN steps that hand the covered input and more go on with the flush
     * until all of it is consumed and a step leaves room in `dst`. */
    for (;;) {
        rc = wasmos_compress_step(s,
                                  g_seq + in,
                                  SEQ_LEN + SEQ_EXTRA - in,
                                  &c,
                                  g_seq_z + out,
                                  4096u,
                                  &p,
                                  WASMOS_COMPRESS_RUN);
        in += c;
        out += p;
        if (rc != WASMOS_ERR_NONE || out > sizeof(g_seq_z) - 4096u)
            return __LINE__;
        if (in >= SEQ_LEN && p < 4096u)
            break;
    }
    /* The bytes written so far decode to at least the flushed input; bzip2's
     * to all of it short of the block whose last partial byte is held. */
    uint32_t n = 0u;
    wasmos_compress_stream_t* d = NULL;
    if (wasmos_compress_new(method, WASMOS_COMPRESS_DECODE, 0, &d) != WASMOS_ERR_NONE)
        return __LINE__;
    rc = wasmos_compress_step(
        d, g_seq_z, out, &c, g_seq_back, sizeof(g_seq_back), &n, WASMOS_COMPRESS_RUN);
    wasmos_compress_free(d);
    if (rc != WASMOS_ERR_NONE || c != out || memcmp(g_seq_back, g_seq, n) != 0 ||
        (n < SEQ_LEN && method != WASMOS_COMPRESS_BZIP2))
        return __LINE__;
    for (;;) {
        rc = wasmos_compress_step(
            s, NULL, 0u, &c, g_seq_z + out, sizeof(g_seq_z) - out, &p, WASMOS_COMPRESS_FINISH);
        out += p;
        if (rc == WASMOS_COMPRESS_END)
            break;
        if (rc != WASMOS_ERR_NONE)
            return __LINE__;
    }
    wasmos_compress_free(s);
    return seq_check(method, out, in) ? 0 : __LINE__;
}

static int test_encoder_sequencing(void) {
    seq_fill();
    for (uint32_t m = 0; m < METHOD_COUNT; ++m) {
        if (!carried(k_methods[m]))
            continue;
        int line = seq_finish(k_methods[m]);
        if (line == 0)
            line = seq_flush(k_methods[m]);
        if (line != 0) {
            fprintf(stderr, "test_encoder_sequencing: method %u\n", k_methods[m]);
            return line;
        }
    }
    return 0;
}

/* ---- memory limits ---------------------------------------------------------- */

/* A zstd frame of one raw byte whose header asks for a window of
 * 2^window_log bytes (RFC 8878 3.1.1.1.2: no single segment, exponent
 * window_log - 10, mantissa 0). */
static uint32_t zstd_window_frame(uint8_t* out, uint32_t window_log) {
    static const uint8_t k_head[] = {0x28, 0xb5, 0x2f, 0xfd, 0x00};
    memcpy(out, k_head, sizeof(k_head));
    out[5] = (uint8_t)((window_log - 10u) << 3);
    out[6] = 0x09; /* last block, raw, 1 byte */
    out[7] = 0x00;
    out[8] = 0x00;
    out[9] = 'z';
    return 10u;
}

/* Reads a .xz block header varint at z[*i]. */
static uint64_t xz_varint(const uint8_t* z, uint32_t* i) {
    uint64_t v = 0u;
    for (uint32_t shift = 0; shift < 63u; shift += 7u) {
        uint8_t b = z[(*i)++];
        v |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u))
            break;
    }
    return v;
}

/* Rewrites the LZMA2 dictionary size byte of the first block header of the
 * .xz stream `z` (xz file format 3.1.5; the property byte is 40 at most)
 * and its CRC32, keeping the header's size so the index still matches. */
static int xz_set_dict_byte(uint8_t* z, uint32_t zlen, uint8_t dict_byte) {
    const uint32_t h = 12u;
    if (zlen < h + 8u)
        return -1;
    uint32_t hsize = ((uint32_t)z[h] + 1u) * 4u;
    uint32_t i = h + 1u;
    uint8_t flags = z[i++];
    if (flags & 0x40u)
        (void)xz_varint(z, &i);
    if (flags & 0x80u)
        (void)xz_varint(z, &i);
    if (xz_varint(z, &i) != 0x21u || xz_varint(z, &i) != 1u)
        return -1;
    z[i] = dict_byte;
    uint32_t crc = wasmos_z_crc32(0u, z + h, hsize - 4u);
    for (uint32_t k = 0; k < 4u; ++k)
        z[h + hsize - 4u + k] = (uint8_t)(crc >> (8u * k));
    return 0;
}

/* A .lzma header (13 bytes) whose dictionary is `dict` bytes, and some
 * bytes after it. */
static uint32_t lzma_alone_hostile(uint8_t* out, uint32_t dict) {
    out[0] = 0x5d;
    for (uint32_t k = 0; k < 4u; ++k)
        out[1u + k] = (uint8_t)(dict >> (8u * k));
    memset(out + 5, 0xff, 8u);
    memset(out + 13, 0x00, 16u);
    return 29u;
}

/* Each decoder holds what its stream asks for only within the stream's
 * limit: hostile headers are TOO_LARGE before any large allocation, and a
 * legitimate stream that needs more than a lowered limit is refused too. */
static int test_memory_limits(void) {
    static uint8_t back[DATA_LEN];
    static uint8_t frame[64];
    uint32_t n = 0u;
    if (carried(WASMOS_COMPRESS_ZSTD)) {
        /* A 1 GiB window under the default limit (2^27). */
        uint32_t flen = zstd_window_frame(frame, 30u);
        alloc_reset();
        if (wasmos_compress_decompress(WASMOS_COMPRESS_ZSTD, frame, flen, back, sizeof(back), &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20) || alloc_peak() > (2u << 20))
            return __LINE__;
        /* A 4 MiB window: decoded under the default, refused under 2 MiB. */
        flen = zstd_window_frame(frame, 22u);
        if (wasmos_compress_decompress(WASMOS_COMPRESS_ZSTD, frame, flen, back, sizeof(back), &n) !=
                WASMOS_ERR_NONE ||
            n != 1u || back[0] != 'z')
            return __LINE__;
        wasmos_compress_stream_t* s = NULL;
        if (wasmos_compress_new(WASMOS_COMPRESS_ZSTD, WASMOS_COMPRESS_DECODE, 0, &s) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_set_limit(s, 2u << 20) != WASMOS_ERR_NONE)
            return __LINE__;
        alloc_reset();
        if (stream_run(s, frame, flen, back, sizeof(back), 3u, 100u, &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20))
            return __LINE__;
        wasmos_compress_free(s);
    }
    if (carried(WASMOS_COMPRESS_XZ)) {
        uint32_t zlen = 0u;
        uint8_t* z = compress_all(WASMOS_COMPRESS_XZ, 0, g_data, 100u, &zlen);
        /* 37: a 1.5 GiB dictionary. */
        if (!z || xz_set_dict_byte(z, zlen, 37u) != 0)
            return __LINE__;
        alloc_reset();
        if (wasmos_compress_decompress(WASMOS_COMPRESS_XZ, z, zlen, back, sizeof(back), &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20) || alloc_peak() > (2u << 20))
            return __LINE__;
        free(z);
        /* Preset 6: an 8 MiB dictionary, refused under a 4 MiB limit. */
        z = compress_all(WASMOS_COMPRESS_XZ, 6, g_data, DATA_LEN, &zlen);
        wasmos_compress_stream_t* s = NULL;
        if (!z ||
            wasmos_compress_new(WASMOS_COMPRESS_XZ, WASMOS_COMPRESS_DECODE, 0, &s) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_set_limit(s, 4u << 20) != WASMOS_ERR_NONE)
            return __LINE__;
        alloc_reset();
        if (stream_run(s, z, zlen, back, sizeof(back), 100u, 1000u, &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20))
            return __LINE__;
        wasmos_compress_free(s);
        free(z);
        /* .lzma: a 1.5 GiB dictionary in the header. */
        uint32_t hlen = lzma_alone_hostile(frame, 1536u << 20);
        alloc_reset();
        if (wasmos_compress_decompress(WASMOS_COMPRESS_LZMA, frame, hlen, back, sizeof(back), &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20))
            return __LINE__;
    }
    if (carried(WASMOS_COMPRESS_BZIP2)) {
        /* BZh9: about 3.6 MiB to decode, refused under 1 MiB, decoded under
         * the default. */
        uint32_t zlen = 0u;
        uint8_t* z = compress_all(WASMOS_COMPRESS_BZIP2, 9, g_data, DATA_LEN, &zlen);
        wasmos_compress_stream_t* s = NULL;
        if (!z ||
            wasmos_compress_new(WASMOS_COMPRESS_BZIP2, WASMOS_COMPRESS_DECODE, 0, &s) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_set_limit(s, WASMOS_COMPRESS_LIMIT_MIN) != WASMOS_ERR_NONE)
            return __LINE__;
        alloc_reset();
        if (stream_run(s, z, zlen, back, sizeof(back), 100u, 1000u, &n) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            alloc_peak() > WASMOS_COMPRESS_LIMIT_MIN)
            return __LINE__;
        wasmos_compress_free(s);
        free(z);
    }
    return 0;
}

/* ---- zip archives ----------------------------------------------------------- */

/* A zip archive written byte by byte, for the archives libcompress's writer
 * never makes: hostile sizes, CRCs, flags, methods and names, and ZIP64
 * records on small entries (APPNOTE 4.3, 4.5.3). */
typedef struct {
    const char* name;
    uint16_t method;
    uint16_t flag;
    uint32_t crc;
    uint64_t usize; /* declared */
    const uint8_t* data;
    uint32_t len; /* the stored bytes: the declared compressed size */
    uint32_t external_fa;
    uint8_t zip64;
} raw_entry_t;

typedef struct {
    uint8_t* buf;
    uint32_t len;
    uint32_t cap;
} raw_buf_t;

static void put(raw_buf_t* b, const void* p, uint32_t n) {
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2u + 1024u;
        b->buf = (uint8_t*)realloc(b->buf, b->cap);
    }
    if (n)
        memcpy(b->buf + b->len, p, n);
    b->len += n;
}
static void put16(raw_buf_t* b, uint32_t v) {
    uint8_t x[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    put(b, x, 2u);
}
static void put32(raw_buf_t* b, uint32_t v) {
    put16(b, v & 0xffffu);
    put16(b, v >> 16);
}
static void put64(raw_buf_t* b, uint64_t v) {
    put32(b, (uint32_t)v);
    put32(b, (uint32_t)(v >> 32));
}

/* Writes `count` entries as an archive; with any zip64 entry, also the
 * ZIP64 end of central directory record and locator. Returns the bytes
 * (malloc'd) and their length. */
static uint8_t* raw_zip(const raw_entry_t* e, uint32_t count, uint32_t* out_len) {
    raw_buf_t b = {NULL, 0u, 0u};
    uint32_t offsets[16];
    int any64 = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t nlen = (uint32_t)strlen(e[i].name);
        offsets[i] = b.len;
        any64 |= e[i].zip64;
        put32(&b, 0x04034b50u);
        put16(&b, e[i].zip64 ? 45u : 20u);
        put16(&b, e[i].flag);
        put16(&b, e[i].method);
        put16(&b, 0u);    /* time */
        put16(&b, 0x21u); /* 1980-01-01 */
        put32(&b, e[i].crc);
        put32(&b, e[i].zip64 ? 0xffffffffu : e[i].len);
        put32(&b, e[i].zip64 ? 0xffffffffu : (uint32_t)e[i].usize);
        put16(&b, nlen);
        put16(&b, e[i].zip64 ? 20u : 0u);
        put(&b, e[i].name, nlen);
        if (e[i].zip64) {
            put16(&b, 1u);
            put16(&b, 16u);
            put64(&b, e[i].usize);
            put64(&b, e[i].len);
        }
        put(&b, e[i].data, e[i].len);
    }
    uint32_t cd = b.len;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t nlen = (uint32_t)strlen(e[i].name);
        put32(&b, 0x02014b50u);
        put16(&b, (3u << 8) | 45u); /* made by Unix */
        put16(&b, e[i].zip64 ? 45u : 20u);
        put16(&b, e[i].flag);
        put16(&b, e[i].method);
        put16(&b, 0u);
        put16(&b, 0x21u);
        put32(&b, e[i].crc);
        put32(&b, e[i].zip64 ? 0xffffffffu : e[i].len);
        put32(&b, e[i].zip64 ? 0xffffffffu : (uint32_t)e[i].usize);
        put16(&b, nlen);
        put16(&b, e[i].zip64 ? 28u : 0u);
        put16(&b, 0u); /* comment */
        put16(&b, 0u); /* disk */
        put16(&b, 0u); /* internal attributes */
        put32(&b, e[i].external_fa ? e[i].external_fa : (0100644u << 16));
        put32(&b, e[i].zip64 ? 0xffffffffu : offsets[i]);
        put(&b, e[i].name, nlen);
        if (e[i].zip64) {
            put16(&b, 1u);
            put16(&b, 24u);
            put64(&b, e[i].usize);
            put64(&b, e[i].len);
            put64(&b, offsets[i]);
        }
    }
    uint32_t cd_size = b.len - cd;
    if (any64) {
        uint32_t eocd64 = b.len;
        put32(&b, 0x06064b50u);
        put64(&b, 44u);
        put16(&b, 45u);
        put16(&b, 45u);
        put32(&b, 0u);
        put32(&b, 0u);
        put64(&b, count);
        put64(&b, count);
        put64(&b, cd_size);
        put64(&b, cd);
        put32(&b, 0x07064b50u);
        put32(&b, 0u);
        put64(&b, eocd64);
        put32(&b, 1u);
    }
    put32(&b, 0x06054b50u);
    put16(&b, 0u);
    put16(&b, 0u);
    put16(&b, any64 ? 0xffffu : count);
    put16(&b, any64 ? 0xffffu : count);
    put32(&b, any64 ? 0xffffffffu : cd_size);
    put32(&b, any64 ? 0xffffffffu : cd);
    put16(&b, 0u);
    *out_len = b.len;
    return b.buf;
}

/* A raw deflate entry of `n` bytes at `src`, declared as `usize` bytes with
 * the CRC of the data (or `crc` when nonzero). */
static raw_entry_t deflate_entry(const char* name, const uint8_t* src, uint32_t n, uint64_t usize,
                                 uint32_t crc, uint8_t** z_out) {
    uint32_t zlen = 0u;
    uint8_t* z =
        compress_all(WASMOS_COMPRESS_DEFLATE, WASMOS_COMPRESS_LEVEL_DEFAULT, src, n, &zlen);
    *z_out = z;
    raw_entry_t e = {name, 8u, 0u, crc ? crc : wasmos_z_crc32(0u, src, n), usize, z, zlen, 0u, 0u};
    return e;
}

/* The zip methods the build carries, with STORE. */
static const uint32_t k_zip_methods[] = {
    WASMOS_COMPRESS_ZIP_STORE,
    WASMOS_COMPRESS_ZIP_DEFLATE,
    WASMOS_COMPRESS_ZIP_BZIP2,
    WASMOS_COMPRESS_ZIP_LZMA,
    WASMOS_COMPRESS_ZIP_ZSTD,
    WASMOS_COMPRESS_ZIP_XZ,
};
static int zip_carried(uint32_t zm) {
    switch (zm) {
    case WASMOS_COMPRESS_ZIP_BZIP2:
        return carried(WASMOS_COMPRESS_BZIP2);
    case WASMOS_COMPRESS_ZIP_LZMA:
        return carried(WASMOS_COMPRESS_LZMA);
    case WASMOS_COMPRESS_ZIP_ZSTD:
        return carried(WASMOS_COMPRESS_ZSTD);
    case WASMOS_COMPRESS_ZIP_XZ:
        return carried(WASMOS_COMPRESS_XZ);
    default:
        return 1;
    }
}

/* Writes an archive of an entry per carried zip method (each `n` - i bytes
 * of g_data from offset i), a directory and an empty file. */
static uint8_t* make_mixed_zip(uint32_t n, uint32_t* len, uint32_t* entries) {
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_create(&zip) != WASMOS_ERR_NONE)
        return NULL;
    uint32_t count = 0u;
    for (size_t i = 0; i < sizeof(k_zip_methods) / sizeof(k_zip_methods[0]); ++i) {
        if (!zip_carried(k_zip_methods[i]))
            continue;
        char name[32];
        snprintf(name, sizeof(name), "dir/m%u.bin", k_zip_methods[i]);
        if (wasmos_compress_zip_add(zip,
                                    name,
                                    (uint32_t)strlen(name),
                                    g_data + i,
                                    n - (uint32_t)i,
                                    k_zip_methods[i],
                                    WASMOS_COMPRESS_LEVEL_DEFAULT,
                                    1700000000 + (int64_t)i * 2) != WASMOS_ERR_NONE)
            return NULL;
        ++count;
    }
    if (wasmos_compress_zip_add(zip,
                                "empty/",
                                6u,
                                NULL,
                                0u,
                                WASMOS_COMPRESS_ZIP_STORE,
                                WASMOS_COMPRESS_LEVEL_DEFAULT,
                                1700000000) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_add(zip,
                                "none.txt",
                                8u,
                                NULL,
                                0u,
                                WASMOS_COMPRESS_ZIP_DEFLATE,
                                WASMOS_COMPRESS_LEVEL_DEFAULT,
                                1700000000) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_finish(zip) != WASMOS_ERR_NONE)
        return NULL;
    const uint8_t* data = NULL;
    if (wasmos_compress_zip_data(zip, &data, len) != WASMOS_ERR_NONE)
        return NULL;
    uint8_t* copy = (uint8_t*)malloc(*len);
    memcpy(copy, data, *len);
    wasmos_compress_zip_free(zip);
    *entries = count + 2u;
    return copy;
}

/* An archive of mixed methods reads back: names, metadata, data whole and in
 * small entry reads. */
static int test_zip_round_trip(void) {
    static uint8_t back[DATA_LEN];
    uint32_t len = 0u, entries = 0u;
    uint8_t* bytes = make_mixed_zip(DATA_LEN, &len, &entries);
    if (!bytes)
        return __LINE__;
    wasmos_compress_zip_t* zip = NULL;
    uint32_t count = 0u;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_count(zip, &count) != WASMOS_ERR_NONE || count != entries)
        return __LINE__;
    uint32_t index = 0u;
    for (size_t i = 0; i < sizeof(k_zip_methods) / sizeof(k_zip_methods[0]); ++i) {
        if (!zip_carried(k_zip_methods[i]))
            continue;
        char name[32], got[32];
        snprintf(name, sizeof(name), "dir/m%u.bin", k_zip_methods[i]);
        uint32_t nlen = 0u;
        if (wasmos_compress_zip_name(zip, index, got, sizeof(got), &nlen) != WASMOS_ERR_NONE ||
            nlen != strlen(name) || memcmp(got, name, nlen) != 0)
            return __LINE__;
        uint32_t found = 99u;
        if (wasmos_compress_zip_find(zip, name, nlen, &found) != WASMOS_ERR_NONE || found != index)
            return __LINE__;
        uint64_t size = 0u, csize = 0u;
        uint32_t method = 0u, crc = 0u, flags = 9u;
        int64_t mtime = 0;
        const uint32_t n = DATA_LEN - (uint32_t)i;
        if (wasmos_compress_zip_stat(zip, index, &size, &csize, &method, &crc, &mtime, &flags) !=
                WASMOS_ERR_NONE ||
            size != n || method != k_zip_methods[i] || crc != wasmos_z_crc32(0u, g_data + i, n) ||
            flags != 0u || mtime != 1700000000 + (int64_t)i * 2)
            return __LINE__;
        if (method != WASMOS_COMPRESS_ZIP_STORE && csize >= size)
            return __LINE__;
        uint32_t out = 0u;
        if (wasmos_compress_zip_read(zip, index, back, sizeof(back), &out) != WASMOS_ERR_NONE ||
            out != n || memcmp(back, g_data + i, n) != 0)
            return __LINE__;
        /* 333-byte entry reads. */
        if (wasmos_compress_zip_entry_open(zip, index) != WASMOS_ERR_NONE)
            return __LINE__;
        uint32_t total = 0u;
        int32_t rc = WASMOS_ERR_NONE;
        while (rc == WASMOS_ERR_NONE) {
            uint32_t p = 0u;
            rc = wasmos_compress_zip_entry_read(zip, back + total, 333u, &p);
            total += p;
        }
        if (rc != WASMOS_COMPRESS_END || total != n || memcmp(back, g_data + i, n) != 0)
            return __LINE__;
        /* Ended: END again, nothing produced. */
        uint32_t p = 7u;
        if (wasmos_compress_zip_entry_read(zip, back, 333u, &p) != WASMOS_COMPRESS_END || p != 0u)
            return __LINE__;
        wasmos_compress_zip_entry_close(zip);
        /* A short buffer: NO_SPACE before decoding. */
        if (wasmos_compress_zip_read(zip, index, back, n - 1u, &out) !=
                WASMOS_ERR_COMPRESS_NO_SPACE ||
            out != 0u)
            return __LINE__;
        ++index;
    }
    uint32_t flags = 0u, out = 7u;
    if (wasmos_compress_zip_stat(zip, index, NULL, NULL, NULL, NULL, NULL, &flags) !=
            WASMOS_ERR_NONE ||
        flags != WASMOS_COMPRESS_ZIP_DIR)
        return __LINE__;
    if (wasmos_compress_zip_read(zip, index + 1u, NULL, 0u, &out) != WASMOS_ERR_NONE || out != 0u)
        return __LINE__;
    char tiny[2];
    uint32_t nlen = 0u;
    if (wasmos_compress_zip_name(zip, 0u, tiny, sizeof(tiny), &nlen) !=
            WASMOS_ERR_COMPRESS_NO_SPACE ||
        nlen < 3u)
        return __LINE__;
    if (wasmos_compress_zip_find(zip, "nope", 4u, &out) != WASMOS_ERR_COMPRESS_NOT_FOUND ||
        wasmos_compress_zip_stat(zip, count, NULL, NULL, NULL, NULL, NULL, NULL) != WASMOS_INVAL ||
        wasmos_compress_zip_add(zip, "x", 1u, NULL, 0u, 0u, 0, 0) != WASMOS_INVAL ||
        wasmos_compress_zip_finish(zip) != WASMOS_INVAL)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    free(bytes);
    return 0;
}

/* Writing refusals: an uncarried or unknown method, bad levels and names; a
 * finished archive takes nothing more. */
static int test_zip_write_refusals(void) {
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_create(&zip) != WASMOS_ERR_NONE)
        return __LINE__;
    const uint8_t* data = NULL;
    uint32_t len = 0u, count = 0u;
    if (wasmos_compress_zip_data(zip, &data, &len) != WASMOS_INVAL ||
        wasmos_compress_zip_count(zip, &count) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_compress_zip_add(
            zip, "a", 1u, g_data, 10u, 98u /* PPMd */, WASMOS_COMPRESS_LEVEL_DEFAULT, 0) !=
        WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
        return __LINE__;
    for (size_t i = 0; i < sizeof(k_zip_methods) / sizeof(k_zip_methods[0]); ++i) {
        if (!zip_carried(k_zip_methods[i]) &&
            wasmos_compress_zip_add(
                zip, "a", 1u, g_data, 10u, k_zip_methods[i], WASMOS_COMPRESS_LEVEL_DEFAULT, 0) !=
                WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
            return __LINE__;
    }
    if (wasmos_compress_zip_add(zip, "a", 1u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 10, 0) !=
            WASMOS_INVAL ||
        wasmos_compress_zip_add(zip, "", 0u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 1, 0) !=
            WASMOS_INVAL ||
        wasmos_compress_zip_add(zip, "a\0b", 3u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 1, 0) !=
            WASMOS_INVAL ||
        wasmos_compress_zip_add(zip, "d/", 2u, g_data, 10u, WASMOS_COMPRESS_ZIP_STORE, 0, 0) !=
            WASMOS_INVAL)
        return __LINE__;
    if (wasmos_compress_zip_add(zip, "ok", 2u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 9, 0) !=
            WASMOS_ERR_NONE ||
        wasmos_compress_zip_finish(zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_finish(zip) != WASMOS_INVAL ||
        wasmos_compress_zip_add(zip, "late", 4u, g_data, 10u, WASMOS_COMPRESS_ZIP_DEFLATE, 9, 0) !=
            WASMOS_INVAL ||
        wasmos_compress_zip_data(zip, &data, &len) != WASMOS_ERR_NONE || len == 0u)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    wasmos_compress_zip_free(NULL);
    return 0;
}

/* An archive whose entry names a method the build lacks reads its metadata
 * and refuses the entry's data with UNSUPPORTED_METHOD. */
static int test_zip_unsupported_entry(void) {
    static uint8_t back[64];
    raw_entry_t e[2] = {
        {"ppmd.bin", 98u, 0u, 0u, 10u, g_data, 10u, 0u, 0u},
        {"zstd.bin", 93u, 0u, 0u, 10u, g_data, 10u, 0u, 0u},
    };
    uint32_t len = 0u, out = 7u;
    uint8_t* bytes = raw_zip(e, 2u, &len);
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t method = 0u;
    if (wasmos_compress_zip_stat(zip, 0u, NULL, NULL, &method, NULL, NULL, NULL) !=
            WASMOS_ERR_NONE ||
        method != 98u)
        return __LINE__;
    if (wasmos_compress_zip_read(zip, 0u, back, sizeof(back), &out) !=
            WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD ||
        out != 0u ||
        wasmos_compress_zip_entry_open(zip, 0u) != WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
        return __LINE__;
    if (!carried(WASMOS_COMPRESS_ZSTD) &&
        wasmos_compress_zip_read(zip, 1u, back, sizeof(back), &out) !=
            WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    free(bytes);
    return 0;
}

/* An encrypted entry (general purpose bit 0, APPNOTE 4.4.4) is flagged and
 * never decoded. */
static int test_zip_encrypted(void) {
    static uint8_t back[256];
    uint8_t* z = NULL;
    raw_entry_t e = deflate_entry("secret.txt", g_data, 100u, 100u, 0u, &z);
    e.flag = 1u;
    uint32_t len = 0u, out = 7u;
    uint8_t* bytes = raw_zip(&e, 1u, &len);
    wasmos_compress_zip_t* zip = NULL;
    uint32_t flags = 0u;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_stat(zip, 0u, NULL, NULL, NULL, NULL, NULL, &flags) !=
            WASMOS_ERR_NONE ||
        flags != WASMOS_COMPRESS_ZIP_ENCRYPTED)
        return __LINE__;
    if (wasmos_compress_zip_read(zip, 0u, back, sizeof(back), &out) !=
            WASMOS_ERR_COMPRESS_ENCRYPTED ||
        out != 0u || wasmos_compress_zip_entry_open(zip, 0u) != WASMOS_ERR_COMPRESS_ENCRYPTED ||
        wasmos_compress_zip_read(zip, 0u, back, 10u, &out) != WASMOS_ERR_COMPRESS_ENCRYPTED)
        return __LINE__;
    char dir[] = "/tmp/libcompress-enc-XXXXXX";
    if (!mkdtemp(dir))
        return __LINE__;
    if (wasmos_compress_zip_extract(zip, 0u, dir, (uint32_t)strlen(dir)) !=
        WASMOS_ERR_COMPRESS_ENCRYPTED)
        return __LINE__;
    char path[128];
    struct stat st;
    snprintf(path, sizeof(path), "%s/secret.txt", dir);
    if (stat(path, &st) == 0)
        return __LINE__;
    rmdir(dir);
    wasmos_compress_zip_free(zip);
    free(bytes);
    free(z);
    return 0;
}

/* A central directory cut short or miscounted is FORMAT when the archive
 * opens: every truncation of a valid archive, an end record counting an
 * entry more than the directory holds, and one placing the directory past
 * the end. */
static int test_zip_truncated(void) {
    uint32_t len = 0u, entries = 0u;
    /* Small entries: each cut makes minizip-ng search the last 64 KiB for
     * the end record. */
    uint8_t* bytes = make_mixed_zip(300u, &len, &entries);
    if (!bytes)
        return __LINE__;
    for (uint32_t cut = 0; cut < len; ++cut) {
        wasmos_compress_zip_t* zip = NULL;
        int32_t rc = wasmos_compress_zip_open(bytes, cut, &zip);
        if (rc >= 0 || zip != NULL)
            return __LINE__;
        if (rc != WASMOS_ERR_COMPRESS_FORMAT)
            return __LINE__;
    }
    /* The end record is the last 22 bytes. */
    uint8_t* bad = (uint8_t*)malloc(len);
    memcpy(bad, bytes, len);
    bad[len - 22u + 8u] = (uint8_t)(entries + 1u);
    bad[len - 22u + 10u] = (uint8_t)(entries + 1u);
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_open(bad, len, &zip) != WASMOS_ERR_COMPRESS_FORMAT || zip != NULL)
        return __LINE__;
    memcpy(bad, bytes, len);
    bad[len - 22u + 8u] = (uint8_t)(entries - 1u);
    bad[len - 22u + 10u] = (uint8_t)(entries - 1u);
    if (wasmos_compress_zip_open(bad, len, &zip) != WASMOS_ERR_COMPRESS_FORMAT || zip != NULL)
        return __LINE__;
    memcpy(bad, bytes, len);
    bad[len - 22u + 16u + 3u] = 0x7fu; /* directory offset past the end */
    if (wasmos_compress_zip_open(bad, len, &zip) != WASMOS_ERR_COMPRESS_FORMAT || zip != NULL)
        return __LINE__;
    /* Not a zip at all. */
    if (wasmos_compress_zip_open(g_data, 1000u, &zip) != WASMOS_ERR_COMPRESS_FORMAT ||
        wasmos_compress_zip_open(NULL, 0u, &zip) != WASMOS_ERR_COMPRESS_FORMAT)
        return __LINE__;
    free(bad);
    free(bytes);
    return 0;
}

/* Data that does not match its central directory: a CRC is CRC, data that
 * ends short of its size is SIZE_MISMATCH, and data that goes on past it is
 * OVERSIZE -- a deflate bomb of 1 MiB of zeros declared as 1000 bytes yields
 * no more than 1000 bytes into any buffer, whole or in entry reads. Each is
 * answered at the end of the data, through every read path, and an
 * extracted file that fails a check is removed. */
static int test_zip_bad_data(void) {
    const uint32_t bomb_len = 1u << 20;
    uint8_t* zeros = (uint8_t*)calloc(1u, bomb_len);
    uint8_t* back = (uint8_t*)malloc(bomb_len + 16u);
    uint8_t *z0 = NULL, *z1 = NULL, *z2 = NULL;
    raw_entry_t e[4];
    e[0] = deflate_entry("crc.bin", g_data, 5000u, 5000u, 0x12345678u, &z0);
    e[1] = deflate_entry("short.bin", g_data, 5000u, 6000u, 0u, &z1);
    e[2] = deflate_entry("bomb.bin", zeros, bomb_len, 1000u, wasmos_z_crc32(0u, zeros, 1000u), &z2);
    /* A stored entry whose stored bytes outrun its declared size. */
    raw_entry_t stored = {
        "stored.bin", 0u, 0u, wasmos_z_crc32(0u, g_data, 100u), 100u, g_data, 200u, 0u, 0u};
    e[3] = stored;
    uint32_t len = 0u, out = 7u;
    uint8_t* bytes = raw_zip(e, 4u, &len);
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE)
        return __LINE__;
    static const int32_t k_expect[4] = {WASMOS_ERR_COMPRESS_CRC,
                                        WASMOS_ERR_COMPRESS_SIZE_MISMATCH,
                                        WASMOS_ERR_COMPRESS_OVERSIZE,
                                        WASMOS_ERR_COMPRESS_OVERSIZE};
    for (uint32_t i = 0; i < 4u; ++i) {
        memset(back, 0xee, bomb_len + 16u);
        if (wasmos_compress_zip_read(zip, i, back, bomb_len, &out) != k_expect[i] || out != 0u)
            return __LINE__;
        /* Nothing past the declared size was written. */
        uint64_t declared = 0u;
        (void)wasmos_compress_zip_stat(zip, i, &declared, NULL, NULL, NULL, NULL, NULL);
        for (uint64_t k = declared; k < declared + 16u && k < bomb_len; ++k) {
            if (back[k] != 0xee)
                return __LINE__;
        }
        if (wasmos_compress_zip_entry_open(zip, i) != WASMOS_ERR_NONE)
            return __LINE__;
        uint64_t total = 0u;
        int32_t rc = WASMOS_ERR_NONE;
        while (rc == WASMOS_ERR_NONE) {
            uint32_t p = 0u;
            rc = wasmos_compress_zip_entry_read(zip, back, 777u, &p);
            total += p;
        }
        if (rc != k_expect[i] || total > declared)
            return __LINE__;
        uint32_t p = 7u;
        if (wasmos_compress_zip_entry_read(zip, back, 777u, &p) != k_expect[i] || p != 0u)
            return __LINE__;
        wasmos_compress_zip_entry_close(zip);
    }
    /* Extraction removes what failed. */
    char dir[] = "/tmp/libcompress-bad-XXXXXX";
    if (!mkdtemp(dir))
        return __LINE__;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (wasmos_compress_zip_extract(zip, i, dir, (uint32_t)strlen(dir)) != k_expect[i])
            return __LINE__;
        char path[128];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", dir, e[i].name);
        if (stat(path, &st) == 0)
            return __LINE__;
    }
    if (rmdir(dir) != 0)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    free(bytes);
    free(z0);
    free(z1);
    free(z2);

    /* The bomb in every other carried method. */
    for (size_t m = 0; m < sizeof(k_zip_methods) / sizeof(k_zip_methods[0]); ++m) {
        uint32_t zm = k_zip_methods[m];
        if (zm == WASMOS_COMPRESS_ZIP_STORE || zm == WASMOS_COMPRESS_ZIP_DEFLATE ||
            !zip_carried(zm))
            continue;
        /* libcompress's writer makes the entry; the test then lowers its
         * declared size in both headers. */
        wasmos_compress_zip_t* w = NULL;
        if (wasmos_compress_zip_create(&w) != WASMOS_ERR_NONE ||
            wasmos_compress_zip_add(
                w, "b", 1u, zeros, bomb_len, zm, WASMOS_COMPRESS_LEVEL_DEFAULT, 0) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_zip_finish(w) != WASMOS_ERR_NONE)
            return __LINE__;
        const uint8_t* data = NULL;
        if (wasmos_compress_zip_data(w, &data, &len) != WASMOS_ERR_NONE)
            return __LINE__;
        uint8_t* copy = (uint8_t*)malloc(len);
        memcpy(copy, data, len);
        wasmos_compress_zip_free(w);
        const uint32_t crc1000 = wasmos_z_crc32(0u, zeros, 1000u);
        int patched = 0;
        for (uint32_t k = 0; k + 46u <= len; ++k) {
            uint32_t sig = (uint32_t)copy[k] | (uint32_t)copy[k + 1] << 8 |
                           (uint32_t)copy[k + 2] << 16 | (uint32_t)copy[k + 3] << 24;
            uint32_t at = sig == 0x04034b50u ? 14u : sig == 0x02014b50u ? 16u : 0u;
            if (!at)
                continue;
            for (uint32_t b = 0; b < 4u; ++b) {
                copy[k + at + b] = (uint8_t)(crc1000 >> (8u * b));
                copy[k + at + 8u + b] = (uint8_t)(1000u >> (8u * b));
            }
            ++patched;
        }
        if (patched != 2)
            return __LINE__;
        if (wasmos_compress_zip_open(copy, len, &zip) != WASMOS_ERR_NONE)
            return __LINE__;
        memset(back, 0xee, 2000u);
        if (wasmos_compress_zip_read(zip, 0u, back, bomb_len, &out) !=
                WASMOS_ERR_COMPRESS_OVERSIZE ||
            back[1000] != 0xee)
            return __LINE__;
        wasmos_compress_zip_free(zip);
        free(copy);
    }
    free(zeros);
    free(back);
    return 0;
}

/* ZIP64: an archive of more than 65535 entries round-trips through the
 * writer's ZIP64 end records, and an archive whose sizes and offsets are
 * all in ZIP64 extra fields reads. */
static int test_zip64(void) {
    const uint32_t many = 70000u;
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_create(&zip) != WASMOS_ERR_NONE)
        return __LINE__;
    for (uint32_t i = 0; i < many; ++i) {
        char name[16];
        int nlen = snprintf(name, sizeof(name), "%u", i);
        if (wasmos_compress_zip_add(zip,
                                    name,
                                    (uint32_t)nlen,
                                    (const uint8_t*)name,
                                    (uint32_t)nlen,
                                    WASMOS_COMPRESS_ZIP_STORE,
                                    0,
                                    0) != WASMOS_ERR_NONE)
            return __LINE__;
    }
    const uint8_t* data = NULL;
    uint32_t len = 0u, count = 0u, out = 0u;
    if (wasmos_compress_zip_finish(zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_data(zip, &data, &len) != WASMOS_ERR_NONE)
        return __LINE__;
    /* The ZIP64 end of central directory locator precedes the end record. */
    if (len < 42u || data[len - 42u] != 0x50 || data[len - 41u] != 0x4b || data[len - 40u] != 6 ||
        data[len - 39u] != 7)
        return __LINE__;
    wasmos_compress_zip_t* rd = NULL;
    if (wasmos_compress_zip_open(data, len, &rd) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_count(rd, &count) != WASMOS_ERR_NONE || count != many)
        return __LINE__;
    char back[16];
    if (wasmos_compress_zip_read(rd, many - 1u, (uint8_t*)back, sizeof(back), &out) !=
            WASMOS_ERR_NONE ||
        out != 5u || memcmp(back, "69999", 5u) != 0)
        return __LINE__;
    wasmos_compress_zip_free(rd);
    wasmos_compress_zip_free(zip);

    /* Hand-made ZIP64 records on small entries. */
    uint8_t* z = NULL;
    raw_entry_t e[2];
    e[0] = deflate_entry("a64.txt", g_data, 4000u, 4000u, 0u, &z);
    e[0].zip64 = 1u;
    raw_entry_t stored = {
        "b64.txt", 0u, 0u, wasmos_z_crc32(0u, g_data, 50u), 50u, g_data, 50u, 0u, 1u};
    e[1] = stored;
    uint8_t* bytes = raw_zip(e, 2u, &len);
    static uint8_t buf[4000];
    uint64_t size = 0u, csize = 0u;
    if (wasmos_compress_zip_open(bytes, len, &rd) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_count(rd, &count) != WASMOS_ERR_NONE || count != 2u ||
        wasmos_compress_zip_stat(rd, 0u, &size, &csize, NULL, NULL, NULL, NULL) !=
            WASMOS_ERR_NONE ||
        size != 4000u || csize != e[0].len)
        return __LINE__;
    if (wasmos_compress_zip_read(rd, 0u, buf, sizeof(buf), &out) != WASMOS_ERR_NONE ||
        out != 4000u || memcmp(buf, g_data, 4000u) != 0)
        return __LINE__;
    if (wasmos_compress_zip_read(rd, 1u, buf, sizeof(buf), &out) != WASMOS_ERR_NONE || out != 50u ||
        memcmp(buf, g_data, 50u) != 0)
        return __LINE__;
    wasmos_compress_zip_free(rd);
    free(bytes);
    free(z);
    return 0;
}

/* Extraction stays inside its directory: names that are absolute, hold a
 * backslash or a drive prefix, or climb with ".." are UNSAFE_NAME and
 * create nothing; a path through a symbolic link already there is
 * UNSAFE_NAME; a symbolic link entry is UNSUPPORTED_ENTRY; safe names
 * extract, directories and all. */
static int test_zip_slip(void) {
    static const char* const k_unsafe[] = {
        "../evil.txt",
        "/abs.txt",
        "a/../../evil.txt",
        "a/..",
        "..",
        "a\\..\\evil",
        "\\evil",
        "C:evil.txt",
        "c:/x.txt",
        "",
        "./../evil",
        "a/./../..",
        "//evil",
    };
    const uint32_t unsafe_count = sizeof(k_unsafe) / sizeof(k_unsafe[0]);
    char parent[] = "/tmp/libcompress-slip-XXXXXX";
    if (!mkdtemp(parent))
        return __LINE__;
    char dir[96], outside[96], path[192];
    snprintf(dir, sizeof(dir), "%s/out", parent);
    snprintf(outside, sizeof(outside), "%s/outside", parent);
    if (mkdir(dir, 0755) != 0 || mkdir(outside, 0755) != 0)
        return __LINE__;
    /* "link" inside the directory leads outside it. */
    snprintf(path, sizeof(path), "%s/link", dir);
    if (symlink(outside, path) != 0)
        return __LINE__;

    /* The writer stores any name; extraction is what refuses. The empty
     * name comes from the raw builder below. */
    wasmos_compress_zip_t* w = NULL;
    if (wasmos_compress_zip_create(&w) != WASMOS_ERR_NONE)
        return __LINE__;
    for (uint32_t i = 0; i < unsafe_count; ++i) {
        if (k_unsafe[i][0] == '\0')
            continue;
        if (wasmos_compress_zip_add(w,
                                    k_unsafe[i],
                                    (uint32_t)strlen(k_unsafe[i]),
                                    g_data,
                                    10u,
                                    WASMOS_COMPRESS_ZIP_DEFLATE,
                                    1,
                                    0) != WASMOS_ERR_NONE)
            return __LINE__;
    }
    static const char* const k_safe[] = {
        "top.txt", "d1/d2/deep.txt", "./dot/x.txt", "d3/", "link/escape.txt"};
    for (uint32_t i = 0; i < 5u; ++i) {
        uint32_t n = (uint32_t)strlen(k_safe[i]);
        int is_dir = k_safe[i][n - 1u] == '/';
        if (wasmos_compress_zip_add(w,
                                    k_safe[i],
                                    n,
                                    is_dir ? NULL : g_data + i,
                                    is_dir ? 0u : 500u,
                                    WASMOS_COMPRESS_ZIP_DEFLATE,
                                    1,
                                    0) != WASMOS_ERR_NONE)
            return __LINE__;
    }
    const uint8_t* data = NULL;
    uint32_t len = 0u;
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_finish(w) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_data(w, &data, &len) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_open(data, len, &zip) != WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t count = 0u;
    (void)wasmos_compress_zip_count(zip, &count);
    const uint32_t dir_len = (uint32_t)strlen(dir);
    for (uint32_t i = 0; i + 5u < count; ++i) {
        if (wasmos_compress_zip_extract(zip, i, dir, dir_len) != WASMOS_ERR_COMPRESS_UNSAFE_NAME)
            return __LINE__;
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        uint32_t index = count - 5u + i;
        if (wasmos_compress_zip_extract(zip, index, dir, dir_len) != WASMOS_ERR_NONE)
            return __LINE__;
    }
    if (wasmos_compress_zip_extract(zip, count - 1u, dir, dir_len) !=
        WASMOS_ERR_COMPRESS_UNSAFE_NAME)
        return __LINE__;
    /* What was extracted, and nothing outside. */
    static const char* const k_files[] = {"top.txt", "d1/d2/deep.txt", "dot/x.txt"};
    for (uint32_t i = 0; i < 3u; ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, k_files[i]);
        FILE* f = fopen(path, "rb");
        if (!f)
            return __LINE__;
        static uint8_t got[600];
        size_t n = fread(got, 1u, sizeof(got), f);
        fclose(f);
        if (n != 500u || memcmp(got, g_data + i, 500u) != 0)
            return __LINE__;
    }
    struct stat st;
    snprintf(path, sizeof(path), "%s/d3", dir);
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return __LINE__;
    snprintf(path, sizeof(path), "%s/escape.txt", outside);
    if (stat(path, &st) == 0)
        return __LINE__;
    snprintf(path, sizeof(path), "%s/evil.txt", parent);
    if (stat(path, &st) == 0)
        return __LINE__;
    snprintf(path, sizeof(path), "/abs.txt");
    if (stat(path, &st) == 0)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    wasmos_compress_zip_free(w);

    /* The empty name, and a symbolic link entry (S_IFLNK in the Unix mode). */
    raw_entry_t e[2] = {
        {"", 0u, 0u, wasmos_z_crc32(0u, g_data, 10u), 10u, g_data, 10u, 0u, 0u},
        {"sym",
         0u,
         0u,
         wasmos_z_crc32(0u, (const uint8_t*)"/etc", 4u),
         4u,
         (const uint8_t*)"/etc",
         4u,
         0120777u << 16,
         0u},
    };
    uint8_t* bytes = raw_zip(e, 2u, &len);
    uint32_t flags = 0u;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_extract(zip, 0u, dir, dir_len) != WASMOS_ERR_COMPRESS_UNSAFE_NAME ||
        wasmos_compress_zip_stat(zip, 1u, NULL, NULL, NULL, NULL, NULL, &flags) !=
            WASMOS_ERR_NONE ||
        flags != WASMOS_COMPRESS_ZIP_SYMLINK ||
        wasmos_compress_zip_extract(zip, 1u, dir, dir_len) != WASMOS_ERR_COMPRESS_UNSUPPORTED_ENTRY)
        return __LINE__;
    snprintf(path, sizeof(path), "%s/sym", dir);
    if (lstat(path, &st) == 0)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    free(bytes);

    /* Clean up. */
    static const char* const k_rm[] = {
        "top.txt", "d1/d2/deep.txt", "dot/x.txt", "d1/d2", "d1", "dot", "d3", "link"};
    for (uint32_t i = 0; i < sizeof(k_rm) / sizeof(k_rm[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", dir, k_rm[i]);
        if (remove(path) != 0)
            return __LINE__;
    }
    if (rmdir(dir) != 0 || rmdir(outside) != 0 || rmdir(parent) != 0)
        return __LINE__;
    return 0;
}

/* An archive written to and read from a path. */
static int test_zip_path(void) {
    char dir[] = "/tmp/libcompress-path-XXXXXX";
    if (!mkdtemp(dir))
        return __LINE__;
    char path[96];
    snprintf(path, sizeof(path), "%s/a.zip", dir);
    const uint32_t plen = (uint32_t)strlen(path);
    wasmos_compress_zip_t* zip = NULL;
    const uint8_t* data = NULL;
    uint32_t len = 0u, out = 0u, count = 0u;
    if (wasmos_compress_zip_open_path(path, plen, &zip) != WASMOS_ERR_COMPRESS_IO)
        return __LINE__;
    if (wasmos_compress_zip_create_path(path, plen, &zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_add(zip,
                                "f",
                                1u,
                                g_data,
                                DATA_LEN,
                                WASMOS_COMPRESS_ZIP_DEFLATE,
                                WASMOS_COMPRESS_LEVEL_DEFAULT,
                                0) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_finish(zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_data(zip, &data, &len) != WASMOS_INVAL)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    static uint8_t back[DATA_LEN];
    if (wasmos_compress_zip_open_path(path, plen, &zip) != WASMOS_ERR_NONE ||
        wasmos_compress_zip_count(zip, &count) != WASMOS_ERR_NONE || count != 1u ||
        wasmos_compress_zip_read(zip, 0u, back, sizeof(back), &out) != WASMOS_ERR_NONE ||
        out != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    /* A created archive freed unfinished writes no file. */
    char path2[96];
    snprintf(path2, sizeof(path2), "%s/b.zip", dir);
    struct stat st;
    if (wasmos_compress_zip_create_path(path2, (uint32_t)strlen(path2), &zip) != WASMOS_ERR_NONE)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    if (stat(path2, &st) == 0)
        return __LINE__;
    if (remove(path) != 0 || rmdir(dir) != 0)
        return __LINE__;
    return 0;
}

/* Every zip entry decodes under the archive's memory limit: hostile zstd
 * windows, xz and LZMA dictionaries in entries are TOO_LARGE before any
 * large allocation, and a legitimate xz entry with an 8 MiB dictionary
 * decodes under the default limit and is refused under a 4 MiB one. */
static int test_zip_memory_limits(void) {
    static uint8_t back[DATA_LEN];
    static uint8_t frame[64];
    uint32_t len = 0u, out = 0u;
    raw_entry_t e[3];
    uint32_t count = 0u;
    uint8_t* xz = NULL;
    if (carried(WASMOS_COMPRESS_ZSTD)) {
        uint32_t flen = zstd_window_frame(frame, 30u);
        raw_entry_t z = {"window.zst",
                         93u,
                         0u,
                         wasmos_z_crc32(0u, (const uint8_t*)"z", 1u),
                         1u,
                         frame,
                         flen,
                         0u,
                         0u};
        e[count++] = z;
    }
    static uint8_t alone[64];
    if (carried(WASMOS_COMPRESS_XZ)) {
        uint32_t xlen = 0u;
        xz = compress_all(WASMOS_COMPRESS_XZ, 0, g_data, 100u, &xlen);
        if (!xz || xz_set_dict_byte(xz, xlen, 37u) != 0)
            return __LINE__;
        raw_entry_t x = {
            "dict.xz", 95u, 0u, wasmos_z_crc32(0u, g_data, 100u), 100u, xz, xlen, 0u, 0u};
        e[count++] = x;
        /* Zip method 14: version, properties size 5, properties with a
         * 1.5 GiB dictionary (APPNOTE 5.8.8). */
        static const uint8_t k_head[] = {9, 20, 5, 0, 0x5d, 0x00, 0x00, 0x00, 0x60};
        memcpy(alone, k_head, sizeof(k_head));
        memset(alone + sizeof(k_head), 0, 16u);
        raw_entry_t a = {"dict.lzma", 14u, 2u, 0u, 100u, alone, sizeof(k_head) + 16u, 0u, 0u};
        e[count++] = a;
    }
    if (count == 0u)
        return 0;
    uint8_t* bytes = raw_zip(e, count, &len);
    wasmos_compress_zip_t* zip = NULL;
    if (wasmos_compress_zip_open(bytes, len, &zip) != WASMOS_ERR_NONE)
        return __LINE__;
    for (uint32_t i = 0; i < count; ++i) {
        alloc_reset();
        if (wasmos_compress_zip_read(zip, i, back, sizeof(back), &out) !=
                WASMOS_ERR_COMPRESS_TOO_LARGE ||
            g_largest_alloc > (1u << 20) || alloc_peak() > (2u << 20))
            return __LINE__;
    }
    wasmos_compress_zip_free(zip);
    free(bytes);
    free(xz);

    if (carried(WASMOS_COMPRESS_XZ)) {
        wasmos_compress_zip_t* w = NULL;
        const uint8_t* data = NULL;
        if (wasmos_compress_zip_create(&w) != WASMOS_ERR_NONE ||
            wasmos_compress_zip_add(w, "x", 1u, g_data, DATA_LEN, WASMOS_COMPRESS_ZIP_XZ, 6, 0) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_zip_add(w, "l", 1u, g_data, DATA_LEN, WASMOS_COMPRESS_ZIP_LZMA, 6, 0) !=
                WASMOS_ERR_NONE ||
            wasmos_compress_zip_finish(w) != WASMOS_ERR_NONE ||
            wasmos_compress_zip_data(w, &data, &len) != WASMOS_ERR_NONE ||
            wasmos_compress_zip_open(data, len, &zip) != WASMOS_ERR_NONE)
            return __LINE__;
        for (uint32_t i = 0; i < 2u; ++i) {
            alloc_reset();
            if (wasmos_compress_zip_read(zip, i, back, sizeof(back), &out) != WASMOS_ERR_NONE ||
                out != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0 ||
                g_largest_alloc < (8u << 20))
                return __LINE__;
        }
        if (wasmos_compress_zip_set_limit(zip, (4u << 20)) != WASMOS_ERR_NONE ||
            wasmos_compress_zip_set_limit(zip, WASMOS_COMPRESS_LIMIT_MIN - 1u) != WASMOS_INVAL)
            return __LINE__;
        for (uint32_t i = 0; i < 2u; ++i) {
            alloc_reset();
            if (wasmos_compress_zip_read(zip, i, back, sizeof(back), &out) !=
                    WASMOS_ERR_COMPRESS_TOO_LARGE ||
                g_largest_alloc > (1u << 20))
                return __LINE__;
        }
        wasmos_compress_zip_free(zip);
        wasmos_compress_zip_free(w);
    }
    return 0;
}

/* An encoder that cannot allocate answers WASMOS_NOMEM, from a stream and
 * from a zip entry alike -- not FAILED, and not the MZ_* code whose value a
 * transport code shares inside minizip-ng (WASMOS_NOMEM is
 * MZ_VERSION_ERROR) -- and the writing archive is spent. */
static int test_encoder_nomem(void) {
    if (!carried(WASMOS_COMPRESS_XZ))
        return 0;
    wasmos_compress_stream_t* s = NULL;
    wasmos_compress_zip_t* zip = NULL;
    g_alloc_cap = 1u << 20;
    int32_t stream_rc = wasmos_compress_new(WASMOS_COMPRESS_XZ, WASMOS_COMPRESS_ENCODE, 6, &s);
    int32_t create_rc = wasmos_compress_zip_create(&zip);
    int32_t add_rc =
        wasmos_compress_zip_add(zip, "x", 1u, g_data, 1000u, WASMOS_COMPRESS_ZIP_XZ, 6, 0);
    int32_t lzma_rc = WASMOS_ERR_NONE;
    wasmos_compress_zip_t* zip2 = NULL;
    if (wasmos_compress_zip_create(&zip2) == WASMOS_ERR_NONE)
        lzma_rc =
            wasmos_compress_zip_add(zip2, "l", 1u, g_data, 1000u, WASMOS_COMPRESS_ZIP_LZMA, 6, 0);
    g_alloc_cap = SIZE_MAX;
    if (stream_rc != WASMOS_NOMEM || s != NULL || create_rc != WASMOS_ERR_NONE ||
        add_rc != WASMOS_NOMEM || lzma_rc != WASMOS_NOMEM)
        return __LINE__;
    /* Spent: the next entry, which could allocate, answers the same. */
    if (wasmos_compress_zip_add(zip, "y", 1u, g_data, 10u, WASMOS_COMPRESS_ZIP_STORE, 0, 0) !=
            WASMOS_NOMEM ||
        wasmos_compress_zip_finish(zip) != WASMOS_NOMEM)
        return __LINE__;
    wasmos_compress_zip_free(zip);
    wasmos_compress_zip_free(zip2);
    return 0;
}

int main(void) {
    fill();
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_methods),
        WASMOS_TEST_CASE(test_round_trip),
        WASMOS_TEST_CASE(test_detect),
        WASMOS_TEST_CASE(test_unsupported_methods),
        WASMOS_TEST_CASE(test_one_shot_refusals),
        WASMOS_TEST_CASE(test_stream_rules),
        WASMOS_TEST_CASE(test_memory_limits),
        WASMOS_TEST_CASE(test_zip_round_trip),
        WASMOS_TEST_CASE(test_zip_write_refusals),
        WASMOS_TEST_CASE(test_zip_unsupported_entry),
        WASMOS_TEST_CASE(test_zip_encrypted),
        WASMOS_TEST_CASE(test_zip_truncated),
        WASMOS_TEST_CASE(test_zip_bad_data),
        WASMOS_TEST_CASE(test_zip64),
        WASMOS_TEST_CASE(test_zip_slip),
        WASMOS_TEST_CASE(test_zip_path),
        WASMOS_TEST_CASE(test_zip_memory_limits),
        WASMOS_TEST_CASE(test_encoder_nomem),
        WASMOS_TEST_CASE(test_encoder_sequencing),
#ifdef LC_ZIP_MEM_MAX
        WASMOS_TEST_CASE(test_zip_mem_cap),
#endif
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
