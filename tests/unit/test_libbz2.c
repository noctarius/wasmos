/* Host unit test for libbz2 (src/libbz2/include/wasmos/libbz2.h), the bzip2
 * compression libbz2.wlp exports to every language, and for the libbzip2 API
 * (bzlib.h) it exports beside it.
 *
 * These cases pin the header's contract: a round trip at every level,
 * interoperation with libbzip2's own API and with streams the reference
 * bzip2 wrote, concatenated streams, the bound, the packed code each refusal
 * answers -- every truncation of a valid stream, a corrupt signature, block
 * or CRC, bytes after the last stream, a short output buffer and an invalid
 * argument -- for the one-shot calls and for streams moved in small steps,
 * the sequencing of a compressing stream's flush and finish, and the
 * decoder's allocation bound.
 *
 * libbz2.c is compiled into this binary with libbzip2 in the configuration
 * libbz2.wlp is built with (scripts/buildgen/bzip2_sources.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bzlib.h"
#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/libbz2.h"

#define DATA_LEN 70000u

/* The allocator libbz2.c is compiled with here (LIBBZ2_MALLOC and
 * LIBBZ2_FREE, tests/unit/BUILD.py): it records the largest single
 * allocation and the peak of the bytes live at once since a case reset
 * them, and the bytes live now. Each block carries its size in a header of
 * ALLOC_HEADER bytes, which keeps the caller's pointer 16-byte aligned. */
#define ALLOC_HEADER 16u
static size_t g_largest_alloc;
static size_t g_live;
static size_t g_peak_live;

void* test_bz2_malloc(size_t size);
void test_bz2_free(void* ptr);

void* test_bz2_malloc(size_t size) {
    if (size > g_largest_alloc)
        g_largest_alloc = size;
    unsigned char* p = (unsigned char*)malloc(size + ALLOC_HEADER);
    if (!p)
        return NULL;
    memcpy(p, &size, sizeof(size));
    g_live += size;
    if (g_live > g_peak_live)
        g_peak_live = g_live;
    return p + ALLOC_HEADER;
}

void test_bz2_free(void* ptr) {
    if (!ptr)
        return;
    unsigned char* p = (unsigned char*)ptr - ALLOC_HEADER;
    size_t size;
    memcpy(&size, p, sizeof(size));
    g_live -= size;
    free(p);
}

/* Starts recording a case's allocations. */
static void alloc_reset(void) {
    g_largest_alloc = 0u;
    g_peak_live = g_live;
}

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
        g_data[i] = (i % 97u) < 60u ? (uint8_t)("wasmos bzip2 "[i % 13u]) : g_noise[i];
    }
}

static const char k_hello[] = "hello hello hello hello hello";
#define HELLO_LEN 29u
/* `printf %s k_hello | bzip2 -c -9` of bzip2 1.0.8, the same bytes as
 * CPython's bz2.compress(k_hello, 9): one block, then the stream CRC. */
static const uint8_t k_ref_hello[] = {
    0x42, 0x5a, 0x68, 0x39, 0x31, 0x41, 0x59, 0x26, 0x53, 0x59, 0x89, 0xe4, 0xcb, 0x41, 0x00, 0x00,
    0x04, 0x91, 0x00, 0x40, 0x00, 0x02, 0x44, 0xa0, 0x00, 0x30, 0xcd, 0x00, 0x54, 0x86, 0x94, 0xe8,
    0xcd, 0x3a, 0x2a, 0x3c, 0x5d, 0xc9, 0x14, 0xe1, 0x42, 0x42, 0x27, 0x93, 0x2d, 0x04};
/* CPython's bz2.compress(b"", 9): a stream of no block. */
static const uint8_t k_ref_empty[] = {
    0x42, 0x5a, 0x68, 0x39, 0x17, 0x72, 0x45, 0x38, 0x50, 0x90, 0x00, 0x00, 0x00, 0x00};

/* Compresses `src` with the one-shot call into a malloc'd buffer of the
 * bound's size; returns it with its length in *len, or NULL. */
static uint8_t* compress_all(int32_t level, const uint8_t* src, uint32_t n, uint32_t* len) {
    const uint32_t cap = wasmos_bz2_bound(n);
    uint8_t* out = (uint8_t*)malloc(cap ? cap : 1u);
    if (!out || wasmos_bz2_compress(level, src, n, out, cap, len) != WASMOS_ERR_NONE) {
        free(out);
        return NULL;
    }
    return out;
}

/* Decompresses through a stream made with `flags` in `in_step` / `out_step`
 * sized pieces, passing WASMOS_BZ2_FINISH with the last input; returns the
 * last step's answer, the bytes made in *made and consumed in *fed_out. */
static int32_t stream_decompress_fed(uint32_t flags, const uint8_t* z, uint32_t zlen, uint8_t* dst,
                                     uint32_t cap, uint32_t in_step, uint32_t out_step,
                                     uint32_t* made, uint32_t* fed_out) {
    wasmos_bz2_stream_t* s = NULL;
    int32_t rc = wasmos_bz2_decompress_new(flags, &s);
    uint32_t fed = 0u;
    *made = 0u;
    while (rc == WASMOS_ERR_NONE) {
        uint32_t n = zlen - fed < in_step ? zlen - fed : in_step;
        uint32_t room = cap - *made < out_step ? cap - *made : out_step;
        uint32_t used = 0u, produced = 0u;
        uint32_t mode = fed + n == zlen ? WASMOS_BZ2_FINISH : WASMOS_BZ2_RUN;
        rc = wasmos_bz2_step(s, z + fed, n, &used, dst + *made, room, &produced, mode);
        fed += used;
        *made += produced;
        if (rc == WASMOS_ERR_NONE && used == 0u && produced == 0u && room == 0u) {
            break;
        }
    }
    wasmos_bz2_free(s);
    if (fed_out)
        *fed_out = fed;
    return rc;
}

static int32_t stream_decompress(const uint8_t* z, uint32_t zlen, uint8_t* dst, uint32_t cap,
                                 uint32_t in_step, uint32_t out_step, uint32_t* made) {
    return stream_decompress_fed(0u, z, zlen, dst, cap, in_step, out_step, made, NULL);
}

/* Compresses through a stream at `level` in `in_step` / `out_step` sized
 * pieces, RUN until the last input, then FINISH; returns the last step's
 * answer and the bytes in *made. */
static int32_t stream_compress(int32_t level, const uint8_t* src, uint32_t n, uint8_t* dst,
                               uint32_t cap, uint32_t in_step, uint32_t out_step, uint32_t* made) {
    wasmos_bz2_stream_t* s = NULL;
    int32_t rc = wasmos_bz2_compress_new(level, &s);
    uint32_t fed = 0u;
    *made = 0u;
    while (rc == WASMOS_ERR_NONE) {
        uint32_t take = n - fed < in_step ? n - fed : in_step;
        uint32_t room = cap - *made < out_step ? cap - *made : out_step;
        uint32_t used = 0u, produced = 0u;
        uint32_t mode = fed + take == n ? WASMOS_BZ2_FINISH : WASMOS_BZ2_RUN;
        rc = wasmos_bz2_step(s, src + fed, take, &used, dst + *made, room, &produced, mode);
        fed += used;
        *made += produced;
        if (rc == WASMOS_ERR_NONE && room == 0u)
            break;
    }
    wasmos_bz2_free(s);
    return rc;
}

/* Every level, of compressible and incompressible input, decompresses to the
 * input and fits the bound; libbzip2's own decoder agrees. */
static int test_round_trip(void) {
    static uint8_t back[DATA_LEN];
    const uint8_t* inputs[] = {g_data, g_noise};
    for (int32_t level = WASMOS_BZ2_LEVEL_MIN; level <= WASMOS_BZ2_LEVEL_MAX; ++level) {
        for (int i = 0; i < 2; ++i) {
            uint32_t len = 0u;
            uint8_t* z = compress_all(level, inputs[i], DATA_LEN, &len);
            if (!z)
                return __LINE__;
            if (len > wasmos_bz2_bound(DATA_LEN))
                return __LINE__;
            if (i == 0 && len >= DATA_LEN / 2u)
                return __LINE__;
            /* The header's block size digit is the level. */
            if (memcmp(z, "BZh", 3u) != 0 || z[3] != (uint8_t)('0' + level))
                return __LINE__;
            uint32_t n = 0u;
            memset(back, 0, sizeof(back));
            if (wasmos_bz2_decompress(z, len, back, DATA_LEN, &n) != WASMOS_ERR_NONE ||
                n != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                return __LINE__;
            unsigned int out = DATA_LEN;
            memset(back, 0, sizeof(back));
            if (BZ2_bzBuffToBuffDecompress((char*)back, &out, (char*)z, len, 0, 0) != BZ_OK ||
                out != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                return __LINE__;
            free(z);
        }
    }
    return 0;
}

/* Empty input makes a stream that decompresses to nothing; an empty input to
 * decompress is a truncated stream. */
static int test_empty(void) {
    uint8_t z[64];
    uint32_t len = 0u, n = 1u;
    if (wasmos_bz2_compress(9, NULL, 0u, z, sizeof(z), &len) != WASMOS_ERR_NONE ||
        len != sizeof(k_ref_empty) || memcmp(z, k_ref_empty, len) != 0)
        return __LINE__;
    if (wasmos_bz2_decompress(z, len, NULL, 0u, &n) != WASMOS_ERR_NONE || n != 0u)
        return __LINE__;
    if (wasmos_bz2_decompress(NULL, 0u, NULL, 0u, &n) != WASMOS_ERR_BZIP2_TRUNCATED || n != 0u)
        return __LINE__;
    uint8_t out[4];
    if (stream_decompress(NULL, 0u, out, sizeof(out), 1u, 1u, &n) != WASMOS_ERR_BZIP2_TRUNCATED)
        return __LINE__;
    return 0;
}

/* The reference bzip2's stream decompresses, one-shot and streamed; this
 * library writes the same bytes for the same input and level, and
 * libbzip2's own one-shot encoder and decoder interoperate with it. */
static int test_reference_interop(void) {
    uint8_t out[64];
    uint32_t n = 0u;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, sizeof(out), &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    if (stream_decompress(k_ref_hello, sizeof(k_ref_hello), out, sizeof(out), 1u, 1u, &n) !=
            WASMOS_BZ2_END ||
        n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    uint8_t z[128];
    uint32_t len = 0u;
    if (wasmos_bz2_compress(9, (const uint8_t*)k_hello, HELLO_LEN, z, sizeof(z), &len) !=
            WASMOS_ERR_NONE ||
        len != sizeof(k_ref_hello) || memcmp(z, k_ref_hello, len) != 0)
        return __LINE__;
    if (stream_compress(9, (const uint8_t*)k_hello, HELLO_LEN, z, sizeof(z), 3u, 2u, &len) !=
            WASMOS_BZ2_END ||
        len != sizeof(k_ref_hello) || memcmp(z, k_ref_hello, len) != 0)
        return __LINE__;

    static uint8_t big[DATA_LEN + 1024u];
    static uint8_t back[DATA_LEN];
    unsigned int blen = sizeof(big);
    if (BZ2_bzBuffToBuffCompress((char*)big, &blen, (char*)g_data, DATA_LEN, 5, 0, 0) != BZ_OK)
        return __LINE__;
    if (wasmos_bz2_decompress(big, blen, back, DATA_LEN, &n) != WASMOS_ERR_NONE || n != DATA_LEN ||
        memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    if (strncmp(BZ2_bzlibVersion(), "1.0.8", 5u) != 0)
        return __LINE__;
    return 0;
}

/* Streams back to back decompress to the concatenation of their contents
 * (pbzip2, `cat a.bz2 b.bz2`), one-shot and streamed in any step size; what
 * follows the last stream is TRAILING unless it begins with 'B', which
 * begins another stream that must be whole and valid. */
static int test_concatenated(void) {
    uint32_t zlen = 0u;
    uint8_t* z = compress_all(1, g_data, 5000u, &zlen);
    if (!z)
        return __LINE__;
    static uint8_t two[8192];
    static uint8_t out[8192];
    if (zlen + sizeof(k_ref_hello) + 8u > sizeof(two))
        return __LINE__;
    memcpy(two, z, zlen);
    memcpy(two + zlen, k_ref_hello, sizeof(k_ref_hello));
    const uint32_t twolen = zlen + (uint32_t)sizeof(k_ref_hello);
    const uint32_t total = 5000u + HELLO_LEN;
    uint32_t n = 0u;
    if (wasmos_bz2_decompress(two, twolen, out, sizeof(out), &n) != WASMOS_ERR_NONE || n != total ||
        memcmp(out, g_data, 5000u) != 0 || memcmp(out + 5000u, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    /* Exactly the room: fits; one byte less, across the boundary: NO_SPACE. */
    if (wasmos_bz2_decompress(two, twolen, out, total, &n) != WASMOS_ERR_NONE || n != total)
        return __LINE__;
    if (wasmos_bz2_decompress(two, twolen, out, total - 1u, &n) != WASMOS_ERR_BZIP2_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_bz2_decompress(two, twolen, out, 5000u, &n) != WASMOS_ERR_BZIP2_NO_SPACE)
        return __LINE__;
    const uint32_t steps[][2] = {{1u, 1u}, {7u, 13u}, {twolen, sizeof(out)}};
    for (int i = 0; i < 3; ++i) {
        uint32_t fed = 0u;
        memset(out, 0, sizeof(out));
        if (stream_decompress_fed(
                0u, two, twolen, out, sizeof(out), steps[i][0], steps[i][1], &n, &fed) !=
                WASMOS_BZ2_END ||
            n != total || fed != twolen || memcmp(out, g_data, 5000u) != 0 ||
            memcmp(out + 5000u, k_hello, HELLO_LEN) != 0)
            return __LINE__;
    }
    /* Every cut inside the second stream is TRUNCATED. */
    for (uint32_t cut = zlen + 1u; cut < twolen; ++cut) {
        if (wasmos_bz2_decompress(two, cut, out, sizeof(out), &n) != WASMOS_ERR_BZIP2_TRUNCATED ||
            n != 0u) {
            fprintf(stderr, "cut %u\n", cut);
            return __LINE__;
        }
        if (stream_decompress(two, cut, out, sizeof(out), 5u, 64u, &n) !=
            WASMOS_ERR_BZIP2_TRUNCATED) {
            fprintf(stderr, "stream cut %u\n", cut);
            return __LINE__;
        }
    }
    /* A stream, then junk: TRAILING one-shot; a decompressing stream ends
     * at the junk and leaves it unconsumed. */
    memcpy(two + zlen, "junk", 4u);
    if (wasmos_bz2_decompress(two, zlen + 4u, out, sizeof(out), &n) != WASMOS_ERR_BZIP2_TRAILING ||
        n != 0u)
        return __LINE__;
    uint32_t fed = 0u;
    if (stream_decompress_fed(0u, two, zlen + 4u, out, sizeof(out), 64u, 64u, &n, &fed) !=
            WASMOS_BZ2_END ||
        fed != zlen || n != 5000u)
        return __LINE__;
    /* A stream, then a lone 'B': the next stream is cut short. */
    two[zlen] = 'B';
    if (wasmos_bz2_decompress(two, zlen + 1u, out, sizeof(out), &n) != WASMOS_ERR_BZIP2_TRUNCATED)
        return __LINE__;
    /* A stream, then 'B' and no bzip2 signature: DATA. */
    memcpy(two + zlen, "BZx9", 4u);
    if (wasmos_bz2_decompress(two, zlen + 4u, out, sizeof(out), &n) != WASMOS_ERR_BZIP2_DATA)
        return __LINE__;
    if (stream_decompress(two, zlen + 4u, out, sizeof(out), 64u, 64u, &n) != WASMOS_ERR_BZIP2_DATA)
        return __LINE__;
    /* A RUN step that ends at a stream's end waits: the next byte decides. */
    wasmos_bz2_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    if (wasmos_bz2_decompress_new(0u, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, z, zlen, &used, out, sizeof(out), &made, WASMOS_BZ2_RUN) !=
            WASMOS_ERR_NONE ||
        used != zlen || made != 5000u)
        return __LINE__;
    if (wasmos_bz2_step(
            s, k_ref_hello, sizeof(k_ref_hello), &used, out, sizeof(out), &made, WASMOS_BZ2_RUN) !=
            WASMOS_ERR_NONE ||
        used != sizeof(k_ref_hello) || made != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    if (wasmos_bz2_step(s, NULL, 0u, &used, out, sizeof(out), &made, WASMOS_BZ2_FINISH) !=
            WASMOS_BZ2_END ||
        used != 0u || made != 0u)
        return __LINE__;
    /* Ended: every later step answers END and moves nothing. */
    if (wasmos_bz2_step(
            s, k_ref_hello, sizeof(k_ref_hello), &used, out, sizeof(out), &made, WASMOS_BZ2_RUN) !=
            WASMOS_BZ2_END ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_bz2_free(s);
    free(z);
    return 0;
}

static int test_bound(void) {
    if (wasmos_bz2_bound(0u) != 600u)
        return __LINE__;
    if (wasmos_bz2_bound(DATA_LEN) != DATA_LEN + DATA_LEN / 100u + 600u)
        return __LINE__;
    if (wasmos_bz2_bound(UINT32_MAX) != 0u)
        return __LINE__;
    /* Incompressible input at every level fits the bound. */
    for (int32_t level = WASMOS_BZ2_LEVEL_MIN; level <= WASMOS_BZ2_LEVEL_MAX; level += 4) {
        uint32_t len = 0u;
        uint8_t* z = compress_all(level, g_noise, DATA_LEN, &len);
        if (!z)
            return __LINE__;
        free(z);
    }
    return 0;
}

/* Every proper prefix of a stream is TRUNCATED, one-shot and as the last
 * input of a stream. */
static int test_every_truncation(void) {
    uint32_t len = 0u;
    uint8_t* z = compress_all(1, g_data, 3000u, &len);
    if (!z)
        return __LINE__;
    /* Room beyond the content: a stream that wrote all of it while the
     * stream CRC is missing still has room, so FINISH tells it is cut. */
    static uint8_t out[3100];
    const uint8_t* streams[] = {z, k_ref_hello, k_ref_empty};
    const uint32_t lens[] = {len, sizeof(k_ref_hello), sizeof(k_ref_empty)};
    for (int f = 0; f < 3; ++f) {
        for (uint32_t cut = 0u; cut < lens[f]; ++cut) {
            uint32_t n = 7u;
            if (wasmos_bz2_decompress(streams[f], cut, out, sizeof(out), &n) !=
                    WASMOS_ERR_BZIP2_TRUNCATED ||
                n != 0u) {
                fprintf(stderr, "stream %d cut %u\n", f, cut);
                return __LINE__;
            }
            int32_t src = stream_decompress(streams[f], cut, out, sizeof(out), 7u, 64u, &n);
            if (src != WASMOS_ERR_BZIP2_TRUNCATED) {
                fprintf(stderr, "stream %d cut %u stream %d made %u\n", f, cut, (int)src, n);
                return __LINE__;
            }
        }
    }
    free(z);
    return 0;
}

/* A bad signature, block size digit, block or CRC is DATA; no single bit
 * flip of a stream decompresses to anything but its content. */
static int test_corrupt(void) {
    uint8_t bad[sizeof(k_ref_hello)];
    uint8_t out[64];
    uint32_t n = 0u;
    static const struct {
        uint32_t at;
        uint8_t byte;
    } k_edits[] = {
        {0u, 'X'},   /* signature */
        {2u, 'H'},   /* signature: "BZH" */
        {3u, '0'},   /* block size digit 0 */
        {3u, 'a'},   /* block size digit not a digit */
        {4u, 0x00},  /* block magic */
        {10u, 0x00}, /* block CRC */
        {44u, 0x00}, /* stream CRC */
    };
    for (size_t i = 0; i < sizeof(k_edits) / sizeof(k_edits[0]); ++i) {
        memcpy(bad, k_ref_hello, sizeof(bad));
        bad[k_edits[i].at] = k_edits[i].byte;
        if (wasmos_bz2_decompress(bad, sizeof(bad), out, sizeof(out), &n) !=
                WASMOS_ERR_BZIP2_DATA ||
            n != 0u) {
            fprintf(stderr, "edit %zu\n", i);
            return __LINE__;
        }
        if (stream_decompress(bad, sizeof(bad), out, sizeof(out), 3u, 5u, &n) !=
            WASMOS_ERR_BZIP2_DATA) {
            fprintf(stderr, "stream edit %zu\n", i);
            return __LINE__;
        }
    }
    for (uint32_t bit = 0u; bit < sizeof(k_ref_hello) * 8u; ++bit) {
        memcpy(bad, k_ref_hello, sizeof(bad));
        bad[bit / 8u] ^= (uint8_t)(1u << (bit % 8u));
        int32_t rc = wasmos_bz2_decompress(bad, sizeof(bad), out, sizeof(out), &n);
        if (rc == WASMOS_ERR_NONE && (n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)) {
            fprintf(stderr, "bit %u\n", bit);
            return __LINE__;
        }
        if (rc != WASMOS_ERR_NONE && rc != WASMOS_ERR_BZIP2_DATA &&
            rc != WASMOS_ERR_BZIP2_TRUNCATED && rc != WASMOS_ERR_BZIP2_TRAILING &&
            rc != WASMOS_ERR_BZIP2_NO_SPACE) {
            fprintf(stderr, "bit %u rc %d\n", bit, (int)rc);
            return __LINE__;
        }
    }
    return 0;
}

/* A short output buffer is NO_SPACE with *out_len 0, compressing and
 * decompressing. */
static int test_no_space(void) {
    uint8_t out[64];
    uint32_t n = 7u;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, HELLO_LEN - 1u, &n) !=
            WASMOS_ERR_BZIP2_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), NULL, 0u, &n) !=
        WASMOS_ERR_BZIP2_NO_SPACE)
        return __LINE__;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, HELLO_LEN, &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN)
        return __LINE__;
    n = 7u;
    if (wasmos_bz2_compress(
            9, (const uint8_t*)k_hello, HELLO_LEN, out, sizeof(k_ref_hello) - 1u, &n) !=
            WASMOS_ERR_BZIP2_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_bz2_compress(9, (const uint8_t*)k_hello, HELLO_LEN, NULL, 0u, &n) !=
            WASMOS_ERR_BZIP2_NO_SPACE ||
        n != 0u)
        return __LINE__;
    return 0;
}

/* NULL arguments, levels and flags out of range are WASMOS_INVAL, and
 * *out_len is zeroed before any refusal. */
static int test_invalid(void) {
    uint8_t out[64];
    uint32_t n = 7u;
    wasmos_bz2_stream_t* s = (wasmos_bz2_stream_t*)out;
    if (wasmos_bz2_compress(0, (const uint8_t*)k_hello, HELLO_LEN, out, sizeof(out), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_bz2_compress(10, (const uint8_t*)k_hello, HELLO_LEN, out, sizeof(out), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_bz2_compress(9, NULL, 4u, out, sizeof(out), &n) != WASMOS_INVAL || n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), NULL, 4u, &n) != WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_bz2_decompress(NULL, 4u, out, sizeof(out), &n) != WASMOS_INVAL || n != 0u)
        return __LINE__;
    if (wasmos_bz2_compress(9, (const uint8_t*)k_hello, HELLO_LEN, out, sizeof(out), NULL) !=
            WASMOS_INVAL ||
        wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, sizeof(out), NULL) !=
            WASMOS_INVAL)
        return __LINE__;
    if (wasmos_bz2_compress_new(0, &s) != WASMOS_INVAL || s != NULL)
        return __LINE__;
    s = (wasmos_bz2_stream_t*)out;
    if (wasmos_bz2_decompress_new(2u, &s) != WASMOS_INVAL || s != NULL)
        return __LINE__;
    if (wasmos_bz2_compress_new(9, NULL) != WASMOS_INVAL ||
        wasmos_bz2_decompress_new(0u, NULL) != WASMOS_INVAL)
        return __LINE__;
    wasmos_bz2_free(NULL);
    return 0;
}

/* Streams in small steps, with and without the small-memory decoder, and a
 * flush whose output decodes to all input so far. */
static int test_streams(void) {
    static uint8_t z[DATA_LEN + 2048u];
    static uint8_t back[DATA_LEN];
    uint32_t zlen = 0u, n = 0u;
    if (stream_compress(3, g_data, DATA_LEN, z, sizeof(z), 1000u, 77u, &zlen) != WASMOS_BZ2_END)
        return __LINE__;
    if (wasmos_bz2_decompress(z, zlen, back, DATA_LEN, &n) != WASMOS_ERR_NONE || n != DATA_LEN ||
        memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    for (uint32_t flags = 0u; flags <= WASMOS_BZ2_SMALL; ++flags) {
        memset(back, 0, sizeof(back));
        if (stream_decompress_fed(flags, z, zlen, back, DATA_LEN, 333u, 1000u, &n, NULL) !=
                WASMOS_BZ2_END ||
            n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
            return __LINE__;
    }

    /* RUN the first half, FLUSH in 50-byte output steps, then RUN and
     * FINISH the rest: the flush ends the block, so it writes the block's
     * compressed bytes (all but the bits of a last partial byte), and the
     * whole stream decodes to the input. */
    wasmos_bz2_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    const uint32_t half = DATA_LEN / 2u;
    if (wasmos_bz2_compress_new(9, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 10000u, &used, z, sizeof(z), &made, WASMOS_BZ2_RUN) !=
            WASMOS_ERR_NONE ||
        used != 10000u || made != 0u)
        return __LINE__;
    uint32_t fed = used;
    zlen = made;
    int32_t rc;
    do {
        rc = wasmos_bz2_step(
            s, g_data + fed, half - fed, &used, z + zlen, 50u, &made, WASMOS_BZ2_FLUSH);
        fed += used;
        zlen += made;
    } while (rc == WASMOS_ERR_NONE && made == 50u);
    if (rc != WASMOS_ERR_NONE || fed != half)
        return __LINE__;
    uint32_t one_shot = 0u;
    uint8_t* whole = compress_all(9, g_data, half, &one_shot);
    if (!whole)
        return __LINE__;
    free(whole);
    /* The block and its header are out: the one-shot stream of the same
     * bytes adds the stream's end marker and CRC (10 bytes) and the bits
     * that pad its last byte. */
    if (zlen + 16u < one_shot || zlen >= one_shot)
        return __LINE__;
    if (wasmos_bz2_step(s,
                        g_data + fed,
                        DATA_LEN - fed,
                        &used,
                        z + zlen,
                        sizeof(z) - zlen,
                        &made,
                        WASMOS_BZ2_RUN) != WASMOS_ERR_NONE ||
        used != DATA_LEN - fed)
        return __LINE__;
    zlen += made;
    if (wasmos_bz2_step(s, NULL, 0u, &used, z + zlen, sizeof(z) - zlen, &made, WASMOS_BZ2_FINISH) !=
        WASMOS_BZ2_END)
        return __LINE__;
    zlen += made;
    wasmos_bz2_free(s);
    if (wasmos_bz2_decompress(z, zlen, back, DATA_LEN, &n) != WASMOS_ERR_NONE || n != DATA_LEN ||
        memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    return 0;
}

/* The sequencing a compressing stream enforces and what refused steps
 * answer: none of them moves anything. */
static int test_stream_refusals(void) {
    static uint8_t z[4096];
    uint32_t used = 9u, made = 9u;
    wasmos_bz2_stream_t* s = NULL;
    if (wasmos_bz2_step(NULL, NULL, 0u, &used, NULL, 0u, &made, WASMOS_BZ2_RUN) != WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    if (wasmos_bz2_compress_new(1, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 100u, &used, z, sizeof(z), &made, 3u) != WASMOS_INVAL ||
        wasmos_bz2_step(s, g_data, 100u, NULL, z, sizeof(z), &made, 0u) != WASMOS_INVAL ||
        wasmos_bz2_step(s, NULL, 100u, &used, z, sizeof(z), &made, 0u) != WASMOS_INVAL)
        return __LINE__;
    /* No output room: a FINISH step moves nothing and answers 0. */
    if (wasmos_bz2_step(s, g_data, 2000u, &used, NULL, 0u, &made, WASMOS_BZ2_FINISH) !=
            WASMOS_ERR_NONE ||
        used != 0u || made != 0u)
        return __LINE__;
    /* The FINISH covers 2000 bytes: handing more, fewer, or RUN is refused. */
    if (wasmos_bz2_step(s, g_data, 2001u, &used, z, sizeof(z), &made, WASMOS_BZ2_FINISH) !=
            WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 1999u, &used, z, sizeof(z), &made, WASMOS_BZ2_FINISH) !=
        WASMOS_INVAL)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 2000u, &used, z, sizeof(z), &made, WASMOS_BZ2_RUN) !=
        WASMOS_INVAL)
        return __LINE__;
    /* Its input taken in 10-byte output steps: consumed in the first step,
     * then only an empty input is taken. */
    uint32_t zlen = 0u;
    if (wasmos_bz2_step(s, g_data, 2000u, &used, z, 10u, &made, WASMOS_BZ2_FINISH) !=
            WASMOS_ERR_NONE ||
        used != 2000u || made != 10u)
        return __LINE__;
    zlen = made;
    if (wasmos_bz2_step(s, g_data, 1u, &used, z + zlen, 10u, &made, WASMOS_BZ2_FINISH) !=
            WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    int32_t rc;
    do {
        rc = wasmos_bz2_step(s, NULL, 0u, &used, z + zlen, 10u, &made, WASMOS_BZ2_FINISH);
        zlen += made;
    } while (rc == WASMOS_ERR_NONE);
    if (rc != WASMOS_BZ2_END)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 5u, &used, z, sizeof(z), &made, WASMOS_BZ2_RUN) !=
            WASMOS_BZ2_END ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_bz2_free(s);
    static uint8_t back[2000];
    uint32_t n = 0u;
    if (wasmos_bz2_decompress(z, zlen, back, sizeof(back), &n) != WASMOS_ERR_NONE || n != 2000u ||
        memcmp(back, g_data, 2000u) != 0)
        return __LINE__;

    /* A pending FLUSH needs at least the bytes it covers; more are taken
     * after it. */
    if (wasmos_bz2_compress_new(1, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, g_data, 1000u, &used, z, 5u, &made, WASMOS_BZ2_FLUSH) !=
            WASMOS_ERR_NONE ||
        used != 1000u || made != 5u)
        return __LINE__;
    zlen = made;
    if (wasmos_bz2_step(
            s, g_data + 1000u, 500u, &used, z + zlen, sizeof(z) - zlen, &made, WASMOS_BZ2_RUN) !=
            WASMOS_ERR_NONE ||
        used != 500u)
        return __LINE__;
    zlen += made;
    if (wasmos_bz2_step(s, NULL, 0u, &used, z + zlen, sizeof(z) - zlen, &made, WASMOS_BZ2_FINISH) !=
        WASMOS_BZ2_END)
        return __LINE__;
    zlen += made;
    wasmos_bz2_free(s);
    if (wasmos_bz2_decompress(z, zlen, back, sizeof(back), &n) != WASMOS_ERR_NONE || n != 1500u ||
        memcmp(back, g_data, 1500u) != 0)
        return __LINE__;
    /* A flush over more than a level-1 block stops with its input partly
     * consumed when the output fills: a step handing fewer of the covered
     * bytes is refused, one handing them all goes on. */
    const uint32_t wide = 2u * DATA_LEN;
    uint8_t* both = (uint8_t*)malloc(wide);
    uint8_t* zz = (uint8_t*)malloc(wide);
    uint8_t* again = (uint8_t*)malloc(wide);
    if (!both || !zz || !again)
        return __LINE__;
    memcpy(both, g_data, DATA_LEN);
    memcpy(both + DATA_LEN, g_noise, DATA_LEN);
    if (wasmos_bz2_compress_new(1, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, both, wide, &used, zz, 5u, &made, WASMOS_BZ2_FLUSH) != WASMOS_ERR_NONE ||
        used == 0u || used == wide || made != 5u)
        return __LINE__;
    uint32_t taken = used;
    zlen = made;
    if (wasmos_bz2_step(s,
                        both + taken,
                        wide - taken - 1u,
                        &used,
                        zz + zlen,
                        wide - zlen,
                        &made,
                        WASMOS_BZ2_RUN) != WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    do {
        rc = wasmos_bz2_step(
            s, both + taken, wide - taken, &used, zz + zlen, wide - zlen, &made, WASMOS_BZ2_FINISH);
        taken += used;
        zlen += made;
    } while (rc == WASMOS_ERR_NONE);
    wasmos_bz2_free(s);
    if (rc != WASMOS_BZ2_END || taken != wide ||
        wasmos_bz2_decompress(zz, zlen, again, wide, &n) != WASMOS_ERR_NONE || n != wide ||
        memcmp(again, both, wide) != 0)
        return __LINE__;
    free(both);
    free(zz);
    free(again);

    /* set_block_max is a decompressing stream's, before its first step. */
    if (wasmos_bz2_compress_new(1, &s) != WASMOS_ERR_NONE ||
        wasmos_bz2_set_block_max(s, 5u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_bz2_free(s);
    if (wasmos_bz2_decompress_new(0u, &s) != WASMOS_ERR_NONE ||
        wasmos_bz2_set_block_max(s, 0u) != WASMOS_INVAL ||
        wasmos_bz2_set_block_max(s, 10u) != WASMOS_INVAL ||
        wasmos_bz2_set_block_max(NULL, 5u) != WASMOS_INVAL ||
        wasmos_bz2_set_block_max(s, 9u) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_bz2_step(s, k_ref_hello, 2u, &used, back, sizeof(back), &made, WASMOS_BZ2_RUN) !=
            WASMOS_ERR_NONE ||
        wasmos_bz2_set_block_max(s, 5u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_bz2_free(s);
    return 0;
}

/* A FINISH passed while a FLUSH is pending locks the stream into finishing
 * at once, as wasmos/libbz2.h states: it covers its step's input, so a later
 * RUN or FLUSH step, or one handing other than the covered bytes not yet
 * consumed, is refused -- also when the FINISH step's output was full. */
static int test_finish_during_flush(void) {
    const uint32_t wide = 2u * DATA_LEN;
    uint8_t* both = (uint8_t*)malloc(wide + 16u);
    uint8_t* zz = (uint8_t*)malloc(wide);
    uint8_t* again = (uint8_t*)malloc(wide);
    if (!both || !zz || !again)
        return __LINE__;
    memcpy(both, g_data, DATA_LEN);
    memcpy(both + DATA_LEN, g_noise, DATA_LEN);
    memset(both + wide, 0x5a, 16u);
    for (uint32_t room = 0u; room <= 10u; room += 10u) {
        wasmos_bz2_stream_t* s = NULL;
        uint32_t used = 0u, made = 0u;
        if (wasmos_bz2_compress_new(1, &s) != WASMOS_ERR_NONE)
            return __LINE__;
        /* The flush covers more than a level-1 block: it stops with its
         * input partly consumed when the 10-byte output fills. */
        if (wasmos_bz2_step(s, both, wide, &used, zz, 10u, &made, WASMOS_BZ2_FLUSH) !=
                WASMOS_ERR_NONE ||
            used == 0u || used == wide || made != 10u)
            return __LINE__;
        uint32_t taken = used, zlen = made;
        /* FINISH over the rest, with 10 bytes of room (it drains some of
         * the flush) or none. */
        if (wasmos_bz2_step(
                s, both + taken, wide - taken, &used, zz + zlen, room, &made, WASMOS_BZ2_FINISH) !=
                WASMOS_ERR_NONE ||
            made != room)
            return __LINE__;
        taken += used;
        zlen += made;
        const uint32_t rest = wide - taken;
        const struct {
            uint32_t len;
            uint32_t mode;
        } refused[] = {
            {rest, WASMOS_BZ2_RUN},
            {rest + 16u, WASMOS_BZ2_RUN},
            {rest, WASMOS_BZ2_FLUSH},
            {rest + 1u, WASMOS_BZ2_FINISH},
            {rest - 1u, WASMOS_BZ2_FINISH},
        };
        for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
            used = 9u;
            made = 9u;
            if (wasmos_bz2_step(s,
                                both + taken,
                                refused[i].len,
                                &used,
                                zz + zlen,
                                wide - zlen,
                                &made,
                                refused[i].mode) != WASMOS_INVAL ||
                used != 0u || made != 0u) {
                fprintf(stderr, "room %u refusal %zu accepted\n", room, i);
                return __LINE__;
            }
        }
        int32_t rc;
        do {
            rc = wasmos_bz2_step(s,
                                 both + taken,
                                 wide - taken,
                                 &used,
                                 zz + zlen,
                                 wide - zlen,
                                 &made,
                                 WASMOS_BZ2_FINISH);
            taken += used;
            zlen += made;
        } while (rc == WASMOS_ERR_NONE);
        wasmos_bz2_free(s);
        uint32_t n = 0u;
        if (rc != WASMOS_BZ2_END || taken != wide ||
            wasmos_bz2_decompress(zz, zlen, again, wide, &n) != WASMOS_ERR_NONE || n != wide ||
            memcmp(again, both, wide) != 0)
            return __LINE__;
    }
    free(both);
    free(zz);
    free(again);
    return 0;
}

/* A block size cap judges a bzip2 header's digit only: input that does not
 * begin with "BZh" is DATA under any cap, whole or a byte at a time. */
static int test_block_max_not_bzip2(void) {
    static const uint8_t k_xyz[] = {'X', 'Y', 'Z', '9', 0x31, 0x41, 0x59, 0x26, 0x53, 0x59};
    static const uint8_t k_bzx[] = {'B', 'Z', 'x', '9', 0x31, 0x41, 0x59, 0x26, 0x53, 0x59};
    const uint8_t* inputs[] = {k_xyz, k_bzx, k_ref_hello};
    const int32_t want[] = {
        WASMOS_ERR_BZIP2_DATA, WASMOS_ERR_BZIP2_DATA, WASMOS_ERR_BZIP2_TOO_LARGE};
    uint8_t out[64];
    for (int k = 0; k < 3; ++k) {
        for (uint32_t step = 1u; step <= 10u; step += 9u) {
            wasmos_bz2_stream_t* s = NULL;
            if (wasmos_bz2_decompress_new(0u, &s) != WASMOS_ERR_NONE ||
                wasmos_bz2_set_block_max(s, 1u) != WASMOS_ERR_NONE)
                return __LINE__;
            uint32_t fed = 0u;
            int32_t rc = WASMOS_ERR_NONE;
            while (rc == WASMOS_ERR_NONE && fed < 10u) {
                uint32_t used = 0u, made = 0u;
                rc = wasmos_bz2_step(s,
                                     inputs[k] + fed,
                                     step,
                                     &used,
                                     out,
                                     sizeof(out),
                                     &made,
                                     fed + step >= 10u ? WASMOS_BZ2_FINISH : WASMOS_BZ2_RUN);
                fed += used;
            }
            wasmos_bz2_free(s);
            if (rc != want[k]) {
                fprintf(stderr, "input %d step %u rc %d\n", k, step, (int)rc);
                return __LINE__;
            }
        }
    }
    return 0;
}

/* The decoder allocates what the header's block size asks for and no more:
 * 4 bytes per block byte, or 2.5 with WASMOS_BZ2_SMALL; a stream whose
 * header asks for more than wasmos_bz2_set_block_max allows is TOO_LARGE
 * before any allocation of the block's size, at any step size and in any
 * stream of a sequence. */
static int test_block_memory(void) {
    uint8_t out[64];
    uint32_t n = 0u;
    g_largest_alloc = 0u;
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, sizeof(out), &n) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    if (g_largest_alloc != 900000u * 4u) {
        fprintf(stderr, "largest %zu\n", g_largest_alloc);
        return __LINE__;
    }
    g_largest_alloc = 0u;
    if (stream_decompress_fed(WASMOS_BZ2_SMALL,
                              k_ref_hello,
                              sizeof(k_ref_hello),
                              out,
                              sizeof(out),
                              64u,
                              64u,
                              &n,
                              NULL) != WASMOS_BZ2_END ||
        n != HELLO_LEN)
        return __LINE__;
    if (g_largest_alloc != 900000u * 2u) {
        fprintf(stderr, "largest small %zu\n", g_largest_alloc);
        return __LINE__;
    }
    /* A hostile header alone ("BZh9" and junk) makes the default decoder
     * allocate its block, and nothing more. */
    static const uint8_t k_hostile[] = {'B', 'Z', 'h', '9', 0x31, 0x41, 0x59, 0x26, 0xff, 0xff};
    g_largest_alloc = 0u;
    int32_t rc = wasmos_bz2_decompress(k_hostile, sizeof(k_hostile), out, sizeof(out), &n);
    if (rc != WASMOS_ERR_BZIP2_DATA && rc != WASMOS_ERR_BZIP2_TRUNCATED)
        return __LINE__;
    if (g_largest_alloc > 900000u * 4u)
        return __LINE__;

    /* Capped at level 1, a level-9 header is refused unallocated; a level-1
     * stream decodes within the cap. */
    uint32_t z1len = 0u;
    uint8_t* z1 = compress_all(1, (const uint8_t*)k_hello, HELLO_LEN, &z1len);
    if (!z1)
        return __LINE__;
    static uint8_t seq[256];
    memcpy(seq, z1, z1len);
    memcpy(seq + z1len, k_ref_hello, sizeof(k_ref_hello));
    const uint32_t in_steps[] = {1u, 2u, 3u, 4u, 5u, 256u};
    for (size_t i = 0; i < sizeof(in_steps) / sizeof(in_steps[0]); ++i) {
        const uint8_t* inputs[] = {k_ref_hello, seq};
        const uint32_t lens[] = {sizeof(k_ref_hello), z1len + (uint32_t)sizeof(k_ref_hello)};
        for (int k = 0; k < 2; ++k) {
            wasmos_bz2_stream_t* s = NULL;
            if (wasmos_bz2_decompress_new(0u, &s) != WASMOS_ERR_NONE ||
                wasmos_bz2_set_block_max(s, 1u) != WASMOS_ERR_NONE)
                return __LINE__;
            g_largest_alloc = 0u;
            uint32_t fed = 0u, made = 0u;
            rc = WASMOS_ERR_NONE;
            while (rc == WASMOS_ERR_NONE && fed < lens[k]) {
                uint32_t take = lens[k] - fed < in_steps[i] ? lens[k] - fed : in_steps[i];
                uint32_t used = 0u, produced = 0u;
                rc = wasmos_bz2_step(s,
                                     inputs[k] + fed,
                                     take,
                                     &used,
                                     out + made,
                                     (uint32_t)sizeof(out) - made,
                                     &produced,
                                     WASMOS_BZ2_RUN);
                fed += used;
                made += produced;
            }
            wasmos_bz2_free(s);
            if (rc != WASMOS_ERR_BZIP2_TOO_LARGE) {
                fprintf(stderr, "step %u input %d rc %d\n", in_steps[i], k, (int)rc);
                return __LINE__;
            }
            /* The second input's first stream (level 1) decoded within the
             * cap; the level-9 header was refused before its block. */
            if (g_largest_alloc > 100000u * 4u ||
                (k == 1 && (made != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0))) {
                fprintf(stderr,
                        "step %u input %d largest %zu made %u\n",
                        in_steps[i],
                        k,
                        g_largest_alloc,
                        made);
                return __LINE__;
            }
        }
    }
    free(z1);
    return 0;
}

/* The bytes live at once, against wasmos/libbz2.h's "Memory": a decoder
 * holds 4 bytes per block byte (2.5 with WASMOS_BZ2_SMALL) plus at most
 * DECODER_TABLES; the next stream of a sequence starts after the previous
 * decoder is freed, so two level-9 streams peak as one; a compressor holds
 * 8 bytes per block byte plus at most COMPRESSOR_TABLES. Nothing stays live
 * after. */
#define DECODER_TABLES 65536u
#define COMPRESSOR_TABLES 320000u
static int test_peak_memory(void) {
    uint8_t out[2u * HELLO_LEN];
    uint32_t n = 0u;
    const size_t live = g_live;
    alloc_reset();
    if (wasmos_bz2_decompress(k_ref_hello, sizeof(k_ref_hello), out, sizeof(out), &n) !=
            WASMOS_ERR_NONE ||
        g_peak_live - live > 900000u * 4u + DECODER_TABLES || g_live != live)
        return __LINE__;
    alloc_reset();
    if (stream_decompress_fed(WASMOS_BZ2_SMALL,
                              k_ref_hello,
                              sizeof(k_ref_hello),
                              out,
                              sizeof(out),
                              7u,
                              64u,
                              &n,
                              NULL) != WASMOS_BZ2_END ||
        g_peak_live - live > 900000u * 5u / 2u + DECODER_TABLES || g_live != live)
        return __LINE__;
    static uint8_t two[2u * sizeof(k_ref_hello)];
    memcpy(two, k_ref_hello, sizeof(k_ref_hello));
    memcpy(two + sizeof(k_ref_hello), k_ref_hello, sizeof(k_ref_hello));
    alloc_reset();
    if (wasmos_bz2_decompress(two, sizeof(two), out, sizeof(out), &n) != WASMOS_ERR_NONE ||
        n != 2u * HELLO_LEN || g_peak_live - live > 900000u * 4u + DECODER_TABLES ||
        g_live != live) {
        fprintf(stderr, "two streams peak %zu\n", g_peak_live - live);
        return __LINE__;
    }
    for (uint32_t step = 1u; step <= 47u; step += 46u) {
        alloc_reset();
        if (stream_decompress(two, sizeof(two), out, sizeof(out), step, 64u, &n) !=
                WASMOS_BZ2_END ||
            n != 2u * HELLO_LEN || g_peak_live - live > 900000u * 4u + DECODER_TABLES ||
            g_live != live) {
            fprintf(stderr, "two streams step %u peak %zu\n", step, g_peak_live - live);
            return __LINE__;
        }
    }
    uint32_t zlen = 0u;
    alloc_reset();
    uint8_t* z = compress_all(9, g_data, DATA_LEN, &zlen);
    if (!z || g_peak_live - live > 900000u * 8u + COMPRESSOR_TABLES || g_live != live) {
        fprintf(stderr, "compressor level 9 peak %zu\n", g_peak_live - live);
        return __LINE__;
    }
    free(z);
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
        WASMOS_TEST_CASE(test_concatenated),
        WASMOS_TEST_CASE(test_bound),
        WASMOS_TEST_CASE(test_every_truncation),
        WASMOS_TEST_CASE(test_corrupt),
        WASMOS_TEST_CASE(test_no_space),
        WASMOS_TEST_CASE(test_invalid),
        WASMOS_TEST_CASE(test_streams),
        WASMOS_TEST_CASE(test_stream_refusals),
        WASMOS_TEST_CASE(test_block_memory),
        WASMOS_TEST_CASE(test_finish_during_flush),
        WASMOS_TEST_CASE(test_block_max_not_bzip2),
        WASMOS_TEST_CASE(test_peak_memory),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
