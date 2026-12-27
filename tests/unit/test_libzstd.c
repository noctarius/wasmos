/* Host unit test for libzstd (src/libzstd/include/wasmos/libzstd.h), the
 * Zstandard compression libzstd.wlp exports to every language, and for the
 * zstd API (zstd.h) it exports beside it.
 *
 * These cases pin the header's contract: a round trip at fast, default and
 * strong levels, interoperation with zstd's own API and with frames the
 * reference zstd wrote, concatenated and skippable frames, the frame queries,
 * the bound, and the packed code each refusal answers -- every truncation of
 * a valid frame, a corrupt checksum, magic number, header or block, a frame
 * that names a dictionary or needs too large a window, a short output buffer
 * and an invalid argument -- for the one-shot calls and for streams moved in
 * small steps.
 *
 * libzstd.c is compiled into this binary with zstd in the configuration
 * libzstd.wlp is built with (scripts/buildgen/zstd_sources.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/libzstd.h"
#include "zstd.h"

#define DATA_LEN 70000u

/* The allocator libzstd.c is compiled with here (LIBZSTD_MALLOC and
 * LIBZSTD_FREE, tests/unit/BUILD.py): it records the largest single
 * allocation since a case reset it. */
static size_t g_largest_alloc;

void* test_zstd_malloc(size_t size);
void test_zstd_free(void* ptr);

void* test_zstd_malloc(size_t size) {
    if (size > g_largest_alloc)
        g_largest_alloc = size;
    return malloc(size);
}

void test_zstd_free(void* ptr) {
    free(ptr);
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
        g_data[i] = (i % 97u) < 60u ? (uint8_t)("wasmos zstd "[i % 12u]) : g_noise[i];
    }
}

static const int32_t k_levels[] = {WASMOS_ZSTD_LEVEL_DEFAULT, 1, 3, 9, 19, -1, -5};

static const char k_hello[] = "hello hello hello hello hello";
#define HELLO_LEN 29u
/* compression.zstd.compress(k_hello, level=3) of CPython 3.15 (libzstd
 * 1.6.0): a single-segment frame with its content size, no checksum. */
static const uint8_t k_ref_sized[] = {0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x1d, 0x65,
                                      0x00, 0x00, 0x30, 0x68, 0x65, 0x6c, 0x6c,
                                      0x6f, 0x20, 0x01, 0x00, 0xa9, 0x4b, 0x11};
/* `printf %s k_hello | zstd -c` of the zstd 1.6.0 CLI: a streamed frame with
 * no content size and a checksum (the last 4 bytes). */
static const uint8_t k_ref_streamed[] = {0x28, 0xb5, 0x2f, 0xfd, 0x04, 0x58, 0x65, 0x00, 0x00,
                                         0x30, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x01, 0x00,
                                         0xa9, 0x4b, 0x11, 0x87, 0x4e, 0x20, 0x0a};
/* "hello" as one Raw block (RFC 8878 3.1.1.2): single segment, a 1-byte
 * content size of 5, block header last=1 type=Raw size=5. */
static const uint8_t k_raw_hello[] = {
    0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x05, 0x29, 0x00, 0x00, 'h', 'e', 'l', 'l', 'o'};
/* A skippable frame (RFC 8878 3.1.2) of 3 user bytes. */
static const uint8_t k_skippable[] = {0x50, 0x2a, 0x4d, 0x18, 0x03, 0x00, 0x00, 0x00, 1, 2, 3};
/* An empty frame naming Dictionary_ID 5: header descriptor with a 1-byte
 * dictionary ID, a 1 KiB window, one empty last Raw block. */
static const uint8_t k_needs_dictionary[] = {
    0x28, 0xb5, 0x2f, 0xfd, 0x01, 0x00, 0x05, 0x01, 0x00, 0x00};
/* An empty frame whose window descriptor asks for 2^31 bytes (exponent 21),
 * one empty last Raw block. */
static const uint8_t k_huge_window[] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0xa8, 0x01, 0x00, 0x00};

/* 100 bytes of 'a' as one Raw block in a frame whose window descriptor asks
 * for 2^27 bytes (exponent 17), with no content size: a decoder that buffers
 * its output allocates the whole window for it. */
static uint8_t g_wide_window[4u + 2u + 3u + 100u];

static void fill_wide_window(void) {
    const uint8_t head[] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0x88, 0x21, 0x03, 0x00};
    memcpy(g_wide_window, head, sizeof(head));
    memset(g_wide_window + sizeof(head), 'a', 100u);
}

/* Compresses `src` with the one-shot call into a malloc'd buffer of the
 * bound's size; returns it with its length in *len, or NULL. */
static uint8_t* compress_all(int32_t level, const uint8_t* src, uint32_t n, uint32_t* len) {
    const uint32_t cap = wasmos_zstd_bound(n);
    uint8_t* out = (uint8_t*)malloc(cap ? cap : 1u);
    if (!out || wasmos_zstd_compress(level, src, n, out, cap, len) != WASMOS_ERR_NONE) {
        free(out);
        return NULL;
    }
    return out;
}

/* Decompresses through a stream in `in_step` / `out_step` sized pieces,
 * passing WASMOS_ZSTD_FINISH with the last input; returns the last step's
 * answer and the bytes in *made. */
static int32_t stream_decompress(const uint8_t* z, uint32_t zlen, uint8_t* dst, uint32_t cap,
                                 uint32_t in_step, uint32_t out_step, uint32_t* made) {
    wasmos_zstd_stream_t* s = NULL;
    int32_t rc = wasmos_zstd_decompress_new(&s);
    uint32_t fed = 0u;
    *made = 0u;
    while (rc == WASMOS_ERR_NONE) {
        uint32_t n = zlen - fed < in_step ? zlen - fed : in_step;
        uint32_t room = cap - *made < out_step ? cap - *made : out_step;
        uint32_t used = 0u, produced = 0u;
        uint32_t mode = fed + n == zlen ? WASMOS_ZSTD_FINISH : WASMOS_ZSTD_RUN;
        rc = wasmos_zstd_step(s, z + fed, n, &used, dst + *made, room, &produced, mode);
        fed += used;
        *made += produced;
        if (rc == WASMOS_ERR_NONE && used == 0u && produced == 0u && room == 0u) {
            break;
        }
    }
    wasmos_zstd_free(s);
    return rc;
}

/* Every level, of compressible and incompressible input, decompresses to the
 * input, fits the bound, records its content size and is one frame of its
 * length; zstd's own decoder agrees. */
static int test_round_trip(void) {
    static uint8_t back[DATA_LEN];
    const uint8_t* inputs[] = {g_data, g_noise};
    for (size_t l = 0; l < sizeof(k_levels) / sizeof(k_levels[0]); ++l) {
        for (int i = 0; i < 2; ++i) {
            uint32_t len = 0u;
            uint8_t* z = compress_all(k_levels[l], inputs[i], DATA_LEN, &len);
            if (!z)
                return __LINE__;
            if (len > wasmos_zstd_bound(DATA_LEN))
                return __LINE__;
            if (i == 0 && k_levels[l] > 0 && len >= DATA_LEN / 2u)
                return __LINE__;
            uint64_t size = 0u;
            uint32_t frame = 0u;
            if (wasmos_zstd_content_size(z, len, &size) != WASMOS_ERR_NONE || size != DATA_LEN)
                return __LINE__;
            if (wasmos_zstd_frame_length(z, len, &frame) != WASMOS_ERR_NONE || frame != len)
                return __LINE__;
            uint32_t n = 0u;
            memset(back, 0, sizeof(back));
            if (wasmos_zstd_decompress(z, len, back, DATA_LEN, &n) != WASMOS_ERR_NONE ||
                n != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                return __LINE__;
            memset(back, 0, sizeof(back));
            if (ZSTD_decompress(back, DATA_LEN, z, len) != DATA_LEN ||
                memcmp(back, inputs[i], DATA_LEN) != 0)
                return __LINE__;
            free(z);
        }
    }
    return 0;
}

/* Empty input makes a frame that decompresses to nothing and records size
 * 0; an empty input to decompress is a truncated frame. */
static int test_empty(void) {
    uint8_t z[32];
    uint32_t len = 0u, n = 1u;
    uint64_t size = 1u;
    if (wasmos_zstd_compress(3, NULL, 0u, z, sizeof(z), &len) != WASMOS_ERR_NONE || len == 0u)
        return __LINE__;
    if (wasmos_zstd_decompress(z, len, NULL, 0u, &n) != WASMOS_ERR_NONE || n != 0u)
        return __LINE__;
    if (wasmos_zstd_content_size(z, len, &size) != WASMOS_ERR_NONE || size != 0u)
        return __LINE__;
    if (wasmos_zstd_decompress(NULL, 0u, NULL, 0u, &n) != WASMOS_ERR_ZSTD_TRUNCATED || n != 0u)
        return __LINE__;
    return 0;
}

/* Frames the reference zstd wrote decompress, one-shot and streamed, and
 * report their content size and length; a frame of zstd's own one-shot
 * encoder decompresses here, and this library's frame there. */
static int test_reference_interop(void) {
    uint8_t out[64];
    uint32_t n = 0u, frame = 0u;
    uint64_t size = 0u;
    if (wasmos_zstd_decompress(k_ref_sized, sizeof(k_ref_sized), out, sizeof(out), &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    if (wasmos_zstd_content_size(k_ref_sized, sizeof(k_ref_sized), &size) != WASMOS_ERR_NONE ||
        size != HELLO_LEN)
        return __LINE__;
    if (wasmos_zstd_decompress(k_ref_streamed, sizeof(k_ref_streamed), out, sizeof(out), &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    if (wasmos_zstd_content_size(k_ref_streamed, sizeof(k_ref_streamed), &size) !=
        WASMOS_ERR_ZSTD_SIZE_UNKNOWN)
        return __LINE__;
    if (wasmos_zstd_frame_length(k_ref_streamed, sizeof(k_ref_streamed), &frame) !=
            WASMOS_ERR_NONE ||
        frame != sizeof(k_ref_streamed))
        return __LINE__;
    if (stream_decompress(k_ref_streamed, sizeof(k_ref_streamed), out, sizeof(out), 1u, 1u, &n) !=
            WASMOS_ZSTD_END ||
        n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    if (wasmos_zstd_decompress(k_raw_hello, sizeof(k_raw_hello), out, sizeof(out), &n) !=
            WASMOS_ERR_NONE ||
        n != 5u || memcmp(out, "hello", 5u) != 0)
        return __LINE__;

    static uint8_t z[DATA_LEN + 1024u];
    static uint8_t back[DATA_LEN];
    size_t zlen = ZSTD_compress(z, sizeof(z), g_data, DATA_LEN, 5);
    if (ZSTD_isError(zlen))
        return __LINE__;
    if (wasmos_zstd_decompress(z, (uint32_t)zlen, back, DATA_LEN, &n) != WASMOS_ERR_NONE ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    uint32_t len = 0u;
    if (wasmos_zstd_compress(7, g_data, DATA_LEN, z, sizeof(z), &len) != WASMOS_ERR_NONE)
        return __LINE__;
    /* The frame carries a checksum: its header descriptor's bit 2. */
    if ((z[4] & 0x04u) == 0u)
        return __LINE__;
    if (ZSTD_decompress(back, DATA_LEN, z, len) != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    return 0;
}

/* Frames back to back, a skippable one among them, decompress to the
 * concatenation of their contents; the queries read the first frame only. */
static int test_concatenated(void) {
    uint8_t in[128];
    uint32_t at = 0u;
    memcpy(in + at, k_ref_sized, sizeof(k_ref_sized));
    at += sizeof(k_ref_sized);
    memcpy(in + at, k_skippable, sizeof(k_skippable));
    at += sizeof(k_skippable);
    memcpy(in + at, k_raw_hello, sizeof(k_raw_hello));
    at += sizeof(k_raw_hello);
    uint8_t out[64];
    uint32_t n = 0u, frame = 0u;
    uint64_t size = 7u;
    if (wasmos_zstd_decompress(in, at, out, sizeof(out), &n) != WASMOS_ERR_NONE ||
        n != HELLO_LEN + 5u || memcmp(out, k_hello, HELLO_LEN) != 0 ||
        memcmp(out + HELLO_LEN, "hello", 5u) != 0)
        return __LINE__;
    if (wasmos_zstd_frame_length(in, at, &frame) != WASMOS_ERR_NONE || frame != sizeof(k_ref_sized))
        return __LINE__;
    if (wasmos_zstd_frame_length(k_skippable, sizeof(k_skippable), &frame) != WASMOS_ERR_NONE ||
        frame != sizeof(k_skippable))
        return __LINE__;
    if (wasmos_zstd_content_size(k_skippable, sizeof(k_skippable), &size) != WASMOS_ERR_NONE ||
        size != 0u)
        return __LINE__;
    /* Only a skippable frame: nothing to write, and no failure. */
    if (wasmos_zstd_decompress(k_skippable, sizeof(k_skippable), NULL, 0u, &n) != WASMOS_ERR_NONE ||
        n != 0u)
        return __LINE__;
    /* A stream ends with the first frame and leaves the rest unconsumed. */
    wasmos_zstd_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, in, at, &used, out, sizeof(out), &made, WASMOS_ZSTD_FINISH) !=
            WASMOS_ZSTD_END ||
        used != sizeof(k_ref_sized) || made != HELLO_LEN)
        return __LINE__;
    wasmos_zstd_free(s);
    return 0;
}

static int test_bound(void) {
    if (wasmos_zstd_bound(0u) != ZSTD_compressBound(0u))
        return __LINE__;
    if (wasmos_zstd_bound(DATA_LEN) < DATA_LEN)
        return __LINE__;
    if (wasmos_zstd_bound(UINT32_MAX) != 0u)
        return __LINE__;
    return 0;
}

/* Every proper prefix of a frame is TRUNCATED, one-shot, as the last input of
 * a stream, and for the frame-length query. */
static int test_every_truncation(void) {
    uint32_t len = 0u;
    uint8_t* z = compress_all(3, g_data, 3000u, &len);
    if (!z)
        return __LINE__;
    /* Room beyond the content: a stream that wrote all of it while the
     * checksum is missing still has room, so FINISH tells it is cut. */
    static uint8_t out[3100];
    const uint8_t* frames[] = {z, k_ref_sized, k_ref_streamed, k_raw_hello};
    const uint32_t lens[] = {len, sizeof(k_ref_sized), sizeof(k_ref_streamed), sizeof(k_raw_hello)};
    for (int f = 0; f < 4; ++f) {
        for (uint32_t cut = 0u; cut < lens[f]; ++cut) {
            uint32_t n = 7u, frame = 7u;
            if (wasmos_zstd_decompress(frames[f], cut, out, sizeof(out), &n) !=
                    WASMOS_ERR_ZSTD_TRUNCATED ||
                n != 0u) {
                fprintf(stderr, "frame %d cut %u\n", f, cut);
                return __LINE__;
            }
            int32_t src = stream_decompress(frames[f], cut, out, sizeof(out), 7u, 64u, &n);
            if (src != WASMOS_ERR_ZSTD_TRUNCATED) {
                fprintf(stderr, "frame %d cut %u stream %d made %u\n", f, cut, (int)src, n);
                return __LINE__;
            }
            if (wasmos_zstd_frame_length(frames[f], cut, &frame) != WASMOS_ERR_ZSTD_TRUNCATED) {
                fprintf(stderr, "frame %d cut %u\n", f, cut);
                return __LINE__;
            }
        }
    }
    /* A header cut short has no content size yet. */
    uint64_t size = 0u;
    if (wasmos_zstd_content_size(k_ref_sized, 5u, &size) != WASMOS_ERR_ZSTD_TRUNCATED)
        return __LINE__;
    free(z);
    return 0;
}

static int32_t decompress_copy(const uint8_t* src, uint32_t len, size_t flip_at, uint8_t flip,
                               uint8_t* out, uint32_t cap, uint32_t* n) {
    uint8_t buf[64];
    memcpy(buf, src, len);
    buf[flip_at] ^= flip;
    return wasmos_zstd_decompress(buf, len, out, cap, n);
}

/* A wrong checksum, magic number, reserved bit or block type is DATA; a
 * dictionary ID is DICTIONARY and a window past 2^27 TOO_LARGE. No single
 * bit flip of a checksummed frame yields wrong content. */
static int test_corrupt(void) {
    uint8_t out[64];
    uint32_t n = 0u;
    const uint32_t sl = sizeof(k_ref_streamed);
    /* The checksum's last byte. */
    if (decompress_copy(k_ref_streamed, sl, sl - 1u, 0x01u, out, sizeof(out), &n) !=
            WASMOS_ERR_ZSTD_DATA ||
        n != 0u)
        return __LINE__;
    /* The magic number. */
    if (decompress_copy(k_ref_streamed, sl, 0u, 0x01u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    /* The header descriptor's reserved bit (RFC 8878 3.1.1.1.1, bit 3). */
    if (decompress_copy(k_ref_streamed, sl, 4u, 0x08u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    /* Block type 3 is reserved: the block header's bits 1-2. */
    if (decompress_copy(k_raw_hello, sizeof(k_raw_hello), 6u, 0x06u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    /* A content size that does not match the content: 6 for "hello". */
    if (decompress_copy(k_raw_hello, sizeof(k_raw_hello), 5u, 0x03u, out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    /* A frame after the first that is no frame. */
    uint8_t junk[sizeof(k_raw_hello) + 4u];
    memcpy(junk, k_raw_hello, sizeof(k_raw_hello));
    memcpy(junk + sizeof(k_raw_hello), "junk", 4u);
    if (wasmos_zstd_decompress(junk, sizeof(junk), out, sizeof(out), &n) != WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    uint64_t size = 0u;
    uint32_t frame = 0u;
    if (wasmos_zstd_content_size((const uint8_t*)"junkjunk", 8u, &size) != WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    if (wasmos_zstd_frame_length((const uint8_t*)"junkjunk", 8u, &frame) != WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    if (wasmos_zstd_decompress(
            k_needs_dictionary, sizeof(k_needs_dictionary), out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_DICTIONARY)
        return __LINE__;
    if (wasmos_zstd_decompress(k_huge_window, sizeof(k_huge_window), out, sizeof(out), &n) !=
        WASMOS_ERR_ZSTD_TOO_LARGE)
        return __LINE__;
    for (uint32_t byte = 0u; byte < sl; ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            n = 0u;
            memset(out, 0, sizeof(out));
            int32_t rc = decompress_copy(
                k_ref_streamed, sl, byte, (uint8_t)(1u << bit), out, sizeof(out), &n);
            if (rc == WASMOS_ERR_NONE) {
                if (n != HELLO_LEN || memcmp(out, k_hello, HELLO_LEN) != 0) {
                    fprintf(stderr, "byte %u bit %d decoded wrong content\n", byte, bit);
                    return __LINE__;
                }
            } else if (rc != WASMOS_ERR_ZSTD_DATA && rc != WASMOS_ERR_ZSTD_TRUNCATED &&
                       rc != WASMOS_ERR_ZSTD_NO_SPACE && rc != WASMOS_ERR_ZSTD_DICTIONARY &&
                       rc != WASMOS_ERR_ZSTD_TOO_LARGE) {
                fprintf(stderr, "byte %u bit %d answered %d\n", byte, bit, (int)rc);
                return __LINE__;
            }
        }
    }
    return 0;
}

/* An output buffer one byte short is NO_SPACE for both directions; the exact
 * size fits. */
static int test_no_space(void) {
    uint8_t out[64];
    uint32_t n = 7u;
    if (wasmos_zstd_decompress(k_ref_sized, sizeof(k_ref_sized), out, HELLO_LEN - 1u, &n) !=
            WASMOS_ERR_ZSTD_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_zstd_decompress(k_ref_streamed, sizeof(k_ref_streamed), NULL, 0u, &n) !=
        WASMOS_ERR_ZSTD_NO_SPACE)
        return __LINE__;
    if (wasmos_zstd_decompress(k_ref_streamed, sizeof(k_ref_streamed), out, HELLO_LEN, &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN)
        return __LINE__;
    /* The second frame does not fit after the first. */
    uint8_t two[2u * sizeof(k_raw_hello)];
    memcpy(two, k_raw_hello, sizeof(k_raw_hello));
    memcpy(two + sizeof(k_raw_hello), k_raw_hello, sizeof(k_raw_hello));
    if (wasmos_zstd_decompress(two, sizeof(two), out, 9u, &n) != WASMOS_ERR_ZSTD_NO_SPACE)
        return __LINE__;
    if (wasmos_zstd_decompress(two, sizeof(two), out, 10u, &n) != WASMOS_ERR_NONE || n != 10u)
        return __LINE__;

    uint32_t len = 0u;
    uint8_t* z = compress_all(3, g_noise, 4096u, &len);
    if (!z)
        return __LINE__;
    uint8_t* small = (uint8_t*)malloc(len);
    uint32_t got = 7u;
    if (!small ||
        wasmos_zstd_compress(3, g_noise, 4096u, small, len - 1u, &got) !=
            WASMOS_ERR_ZSTD_NO_SPACE ||
        got != 0u)
        return __LINE__;
    if (wasmos_zstd_compress(3, g_noise, 4096u, small, len, &got) != WASMOS_ERR_NONE || got != len)
        return __LINE__;
    free(small);
    free(z);
    return 0;
}

static int test_invalid(void) {
    uint8_t buf[64];
    uint32_t n = 0u;
    uint64_t size = 0u;
    wasmos_zstd_stream_t* s = NULL;
    memset(buf, 0, sizeof(buf));
    /* The header's level range is zstd's. */
    if (ZSTD_minCLevel() != WASMOS_ZSTD_LEVEL_MIN || ZSTD_maxCLevel() != WASMOS_ZSTD_LEVEL_MAX)
        return __LINE__;
    if (wasmos_zstd_compress(3, buf, 4u, buf, sizeof(buf), NULL) != WASMOS_INVAL)
        return __LINE__;
    n = 7u;
    if (wasmos_zstd_compress(3, NULL, 4u, buf, sizeof(buf), &n) != WASMOS_INVAL || n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_zstd_compress(WASMOS_ZSTD_LEVEL_MAX + 1, buf, 4u, buf, sizeof(buf), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    if (wasmos_zstd_compress(3, buf, 4u, NULL, 4u, &n) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_compress(WASMOS_ZSTD_LEVEL_MAX + 1, buf, 4u, buf, sizeof(buf), &n) !=
        WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_compress(WASMOS_ZSTD_LEVEL_MIN - 1, buf, 4u, buf, sizeof(buf), &n) !=
        WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_compress(WASMOS_ZSTD_LEVEL_MIN, buf, 4u, buf, sizeof(buf), &n) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_decompress(NULL, 4u, buf, sizeof(buf), &n) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_decompress(buf, 4u, buf, sizeof(buf), NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_content_size(k_ref_sized, sizeof(k_ref_sized), NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_content_size(NULL, 4u, &size) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_frame_length(k_ref_sized, sizeof(k_ref_sized), NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_compress_new(23, &s) != WASMOS_INVAL || s != NULL)
        return __LINE__;
    if (wasmos_zstd_compress_new(3, NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_decompress_new(NULL) != WASMOS_INVAL)
        return __LINE__;
    uint32_t used = 7u, made = 7u;
    if (wasmos_zstd_step(NULL, buf, 1u, &used, buf, 1u, &made, WASMOS_ZSTD_RUN) != WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, buf, 1u, &used, buf, 1u, &made, 3u) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_step(s, NULL, 1u, &used, buf, 1u, &made, WASMOS_ZSTD_RUN) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_step(s, buf, 1u, NULL, buf, 1u, &made, WASMOS_ZSTD_RUN) != WASMOS_INVAL)
        return __LINE__;
    wasmos_zstd_free(s);
    wasmos_zstd_free(NULL);
    return 0;
}

/* Compresses g_data through a stream in `in_step` / `out_step` pieces, with
 * a WASMOS_ZSTD_FLUSH after the first half: what the stream wrote by then
 * decompresses to that half. Returns 0 or a failing line. */
static int stream_round_trip(int32_t level, uint32_t in_step, uint32_t out_step) {
    static uint8_t z[DATA_LEN + 1024u];
    static uint8_t back[DATA_LEN];
    const uint32_t half = DATA_LEN / 2u;
    wasmos_zstd_stream_t* s = NULL;
    if (wasmos_zstd_compress_new(level, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t fed = 0u, zlen = 0u;
    int32_t rc = WASMOS_ERR_NONE;
    /* RUN up to the half, then FLUSH until the half is out. */
    for (int phase = 0; phase < 2; ++phase) {
        const uint32_t until = phase == 0 ? half : DATA_LEN;
        const uint32_t mode = phase == 0 ? WASMOS_ZSTD_FLUSH : WASMOS_ZSTD_FINISH;
        for (;;) {
            uint32_t n = until - fed < in_step ? until - fed : in_step;
            uint32_t room =
                (uint32_t)sizeof(z) - zlen < out_step ? (uint32_t)sizeof(z) - zlen : out_step;
            uint32_t used = 0u, made = 0u;
            const uint32_t m = fed + n == until ? mode : WASMOS_ZSTD_RUN;
            rc = wasmos_zstd_step(s, g_data + fed, n, &used, z + zlen, room, &made, m);
            fed += used;
            zlen += made;
            if (rc < 0)
                return __LINE__;
            if (rc == WASMOS_ZSTD_END)
                break;
            /* A flush is complete once a FLUSH step leaves room in its output. */
            if (phase == 0 && fed == until && m == WASMOS_ZSTD_FLUSH && made < room)
                break;
        }
        if (phase == 0) {
            uint32_t n = 0u;
            int32_t drc = stream_decompress(z, zlen, back, DATA_LEN, zlen, DATA_LEN, &n);
            /* The frame goes on: the half decoded, then TRUNCATED. */
            if (drc != WASMOS_ERR_ZSTD_TRUNCATED || n != half || memcmp(back, g_data, half) != 0)
                return __LINE__;
        }
    }
    if (rc != WASMOS_ZSTD_END)
        return __LINE__;
    uint64_t size = 0u;
    if (wasmos_zstd_content_size(z, zlen, &size) != WASMOS_ERR_ZSTD_SIZE_UNKNOWN)
        return __LINE__;
    uint32_t n = 0u;
    memset(back, 0, sizeof(back));
    if (wasmos_zstd_decompress(z, zlen, back, DATA_LEN, &n) != WASMOS_ERR_NONE || n != DATA_LEN ||
        memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    memset(back, 0, sizeof(back));
    if (stream_decompress(z, zlen, back, DATA_LEN, in_step, out_step, &n) != WASMOS_ZSTD_END ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    wasmos_zstd_free(s);
    return 0;
}

static int test_streams(void) {
    static const uint32_t steps[][2] = {{1u, 1u}, {7u, 5u}, {4096u, 64u}, {DATA_LEN, DATA_LEN}};
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        /* One byte at a time is slow at any level; level 1 keeps it short. */
        int line = stream_round_trip(i == 0 ? 1 : 3, steps[i][0], steps[i][1]);
        if (line != 0)
            return line;
    }
    if (stream_round_trip(-3, 4096u, 4096u) != 0)
        return __LINE__;
    return 0;
}

/* A compressing stream refuses RUN or FLUSH after FINISH; an ended stream
 * answers END and moves nothing; a failed stream repeats its failure; a step
 * with nothing to move answers 0. */
static int test_stream_refusals(void) {
    uint8_t z[256];
    uint8_t tiny[4];
    uint32_t used = 0u, made = 0u;
    wasmos_zstd_stream_t* s = NULL;
    if (wasmos_zstd_compress_new(1, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, NULL, 0u, &used, NULL, 0u, &made, WASMOS_ZSTD_RUN) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, g_data, 100u, &used, tiny, sizeof(tiny), &made, WASMOS_ZSTD_FINISH) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    uint32_t total_used = used;
    uint32_t zlen = made;
    memcpy(z, tiny, made);
    if (wasmos_zstd_step(s, g_data, 100u, &used, tiny, sizeof(tiny), &made, WASMOS_ZSTD_RUN) !=
        WASMOS_INVAL)
        return __LINE__;
    int32_t rc = WASMOS_ERR_NONE;
    while (rc == WASMOS_ERR_NONE) {
        rc = wasmos_zstd_step(s,
                              g_data + total_used,
                              100u - total_used,
                              &used,
                              z + zlen,
                              (uint32_t)sizeof(z) - zlen,
                              &made,
                              WASMOS_ZSTD_FINISH);
        total_used += used;
        zlen += made;
    }
    if (rc != WASMOS_ZSTD_END || total_used != 100u)
        return __LINE__;
    if (wasmos_zstd_step(s, g_data, 100u, &used, tiny, sizeof(tiny), &made, WASMOS_ZSTD_FINISH) !=
            WASMOS_ZSTD_END ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_zstd_free(s);
    uint8_t back[100];
    uint32_t n = 0u;
    if (wasmos_zstd_decompress(z, zlen, back, sizeof(back), &n) != WASMOS_ERR_NONE || n != 100u ||
        memcmp(back, g_data, 100u) != 0)
        return __LINE__;

    /* A corrupt frame fails the step that reads it, and every step after. */
    uint8_t bad[sizeof(k_ref_streamed)];
    memcpy(bad, k_ref_streamed, sizeof(bad));
    bad[sizeof(bad) - 1u] ^= 1u;
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, bad, sizeof(bad), &used, back, sizeof(back), &made, WASMOS_ZSTD_RUN) !=
        WASMOS_ERR_ZSTD_DATA)
        return __LINE__;
    if (wasmos_zstd_step(s,
                         k_ref_sized,
                         sizeof(k_ref_sized),
                         &used,
                         back,
                         sizeof(back),
                         &made,
                         WASMOS_ZSTD_RUN) != WASMOS_ERR_ZSTD_DATA ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_zstd_free(s);

    /* Without FINISH, a frame cut short only waits for more input. */
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(
            s, k_ref_streamed, 10u, &used, back, sizeof(back), &made, WASMOS_ZSTD_RUN) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_step(s, NULL, 0u, &used, back, sizeof(back), &made, WASMOS_ZSTD_FINISH) !=
        WASMOS_ERR_ZSTD_TRUNCATED)
        return __LINE__;
    wasmos_zstd_free(s);
    return 0;
}

/* One-shot decompression writes straight into `dst`: a frame that asks for
 * a 2^27-byte window costs no allocation near that size, whether the output
 * fits or not. A stream holds the frame's window, at most 2^window_log
 * bytes as wasmos_zstd_set_window_max sets it. */
static int test_window_memory(void) {
    fill_wide_window();
    uint8_t out[128];
    uint32_t n = 7u;
    g_largest_alloc = 0u;
    if (wasmos_zstd_decompress(g_wide_window, sizeof(g_wide_window), out, 64u, &n) !=
            WASMOS_ERR_ZSTD_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (g_largest_alloc >= (1u << 20)) {
        fprintf(stderr, "largest allocation %zu\n", g_largest_alloc);
        return __LINE__;
    }
    g_largest_alloc = 0u;
    if (wasmos_zstd_decompress(g_wide_window, sizeof(g_wide_window), out, 100u, &n) !=
            WASMOS_ERR_NONE ||
        n != 100u || out[0] != 'a' || out[99] != 'a')
        return __LINE__;
    if (g_largest_alloc >= (1u << 20)) {
        fprintf(stderr, "largest allocation %zu\n", g_largest_alloc);
        return __LINE__;
    }

    /* A stream limited to 2^20 refuses the frame before allocating for it. */
    wasmos_zstd_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_set_window_max(s, 20u) != WASMOS_ERR_NONE)
        return __LINE__;
    g_largest_alloc = 0u;
    if (wasmos_zstd_step(s,
                         g_wide_window,
                         sizeof(g_wide_window),
                         &used,
                         out,
                         sizeof(out),
                         &made,
                         WASMOS_ZSTD_FINISH) != WASMOS_ERR_ZSTD_TOO_LARGE ||
        g_largest_alloc >= (1u << 20))
        return __LINE__;
    wasmos_zstd_free(s);
    /* The CLI's frame asks for 2^21: refused at 20, decoded at 21. */
    for (uint32_t log = 20u; log <= 21u; ++log) {
        if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE ||
            wasmos_zstd_set_window_max(s, log) != WASMOS_ERR_NONE)
            return __LINE__;
        int32_t rc = wasmos_zstd_step(s,
                                      k_ref_streamed,
                                      sizeof(k_ref_streamed),
                                      &used,
                                      out,
                                      sizeof(out),
                                      &made,
                                      WASMOS_ZSTD_FINISH);
        if (rc != (log == 20u ? WASMOS_ERR_ZSTD_TOO_LARGE : WASMOS_ZSTD_END))
            return __LINE__;
        wasmos_zstd_free(s);
    }
    /* Refused: a log outside the range, a compressing stream, a stream that
     * already stepped. */
    if (wasmos_zstd_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_zstd_set_window_max(s, WASMOS_ZSTD_WINDOW_LOG_MIN - 1u) != WASMOS_INVAL ||
        wasmos_zstd_set_window_max(s, WASMOS_ZSTD_WINDOW_LOG_MAX + 1u) != WASMOS_INVAL ||
        wasmos_zstd_set_window_max(NULL, 20u) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_zstd_step(s, k_ref_sized, 4u, &used, out, sizeof(out), &made, WASMOS_ZSTD_RUN) !=
            WASMOS_ERR_NONE ||
        wasmos_zstd_set_window_max(s, 20u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_zstd_free(s);
    if (wasmos_zstd_compress_new(3, &s) != WASMOS_ERR_NONE ||
        wasmos_zstd_set_window_max(s, 20u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_zstd_free(s);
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
        WASMOS_TEST_CASE(test_window_memory),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
