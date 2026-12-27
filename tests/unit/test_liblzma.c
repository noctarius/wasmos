/* Host unit test for liblzma (src/liblzma/include/wasmos/liblzma.h), the .xz
 * compression liblzma.wlp exports to every language, and for the liblzma API
 * (lzma.h) it exports beside it.
 *
 * These cases pin the header's contract: a round trip at several presets
 * with every integrity check, interoperation with liblzma's own API and with
 * streams the reference xz wrote, multiple streams and stream padding, the
 * bound, the packed code each refusal answers -- every truncation of a valid
 * stream, a corrupt header, block, index or check value, an unsupported
 * check type, bytes after the last stream, a short output buffer and an
 * invalid argument -- for the one-shot calls and for streams moved in small
 * steps, the sequencing of a compressing stream's flush and finish, and the
 * decoder's memory limit.
 *
 * liblzma.c is compiled into this binary with liblzma in the configuration
 * liblzma.wlp is built with (scripts/buildgen/xz_sources.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lzma.h"
#include "test_shuffle.h"
#include "wasmos/api.h"
#include "wasmos/liblzma.h"

#define DATA_LEN 70000u

/* The allocator liblzma.c is compiled with here (LIBLZMA_MALLOC and
 * LIBLZMA_FREE, tests/unit/BUILD.py): it records the largest single
 * allocation and the peak of the bytes live at once since a case reset
 * them, and the bytes live now. Each block carries its size in a header of
 * ALLOC_HEADER bytes, which keeps the caller's pointer 16-byte aligned. */
#define ALLOC_HEADER 16u
static size_t g_largest_alloc;
static size_t g_live;
static size_t g_peak_live;

void* test_lzma_malloc(size_t size);
void test_lzma_free(void* ptr);

void* test_lzma_malloc(size_t size) {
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

void test_lzma_free(void* ptr) {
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
        g_data[i] = (i % 97u) < 60u ? (uint8_t)("wasmos xz lzma "[i % 15u]) : g_noise[i];
    }
}

static const char k_hello[] = "hello hello hello hello hello";
#define HELLO_LEN 29u
/* `printf %s k_hello | xz -c -6` of xz 5.8.5, whose multi-threaded encoder
 * records both sizes in the block header. */
static const uint8_t k_ref_hello_mt[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x04, 0xc0, 0x14, 0x1d,
    0x21, 0x01, 0x16, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x40, 0x69, 0x58,
    0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34, 0x19, 0x49, 0xee, 0x8d, 0xe9, 0x57, 0x3a, 0xc6,
    0xaf, 0x00, 0x00, 0x00, 0x64, 0x78, 0x33, 0x6b, 0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x30, 0x1d,
    0x01, 0xef, 0xc6, 0x9c, 0x1f, 0xb6, 0xf3, 0x7d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
};
/* `xz -c -6 -T1` of xz 5.8.5, the same bytes as CPython's
 * lzma.compress(k_hello): one block (CRC64), the index, the footer. */
static const uint8_t k_ref_hello[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x02, 0x00, 0x21,
    0x01, 0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d,
    0x00, 0x34, 0x19, 0x49, 0xee, 0x8d, 0xe9, 0x57, 0x3a, 0xc6, 0xaf, 0x00, 0x00, 0x00, 0x64,
    0x78, 0x33, 0x6b, 0x7c, 0xde, 0x9b, 0x6d, 0x00, 0x01, 0x28, 0x1d, 0x58, 0x77, 0xdd, 0x1e,
    0x1f, 0xb6, 0xf3, 0x7d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
};
/* The offset of k_ref_hello's CRC64 check value. */
#define REF_HELLO_CHECK 44u
/* `xz -c -6 -T1 --check=sha256` of xz 5.8.5. */
static const uint8_t k_ref_hello_sha256[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x0a, 0xe1, 0xfb, 0x0c, 0xa1, 0x02, 0x00, 0x21, 0x01,
    0x16, 0x00, 0x00, 0x00, 0x74, 0x2f, 0xe5, 0xa3, 0xe0, 0x00, 0x1c, 0x00, 0x0c, 0x5d, 0x00, 0x34,
    0x19, 0x49, 0xee, 0x8d, 0xe9, 0x57, 0x3a, 0xc6, 0xaf, 0x00, 0x00, 0x00, 0xa1, 0x81, 0xbf, 0x87,
    0xa4, 0x25, 0x18, 0x39, 0xd4, 0xb7, 0x13, 0x3e, 0xeb, 0xa7, 0x1b, 0xd1, 0xa9, 0xc0, 0x85, 0xcb,
    0xfe, 0x14, 0xd4, 0x04, 0xd7, 0x32, 0x7a, 0x94, 0x4e, 0x37, 0x91, 0x7e, 0x00, 0x01, 0x40, 0x1d,
    0xf7, 0x96, 0xf9, 0xb3, 0x18, 0x9b, 0x4b, 0x9a, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x59, 0x5a,
};
/* `xz -c -6 -T1` of an empty input: a stream of no block. */
static const uint8_t k_ref_empty[] = {
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x04, 0xe6, 0xd6, 0xb4, 0x46, 0x00, 0x00, 0x00, 0x00,
    0x1c, 0xdf, 0x44, 0x21, 0x1f, 0xb6, 0xf3, 0x7d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 0x59, 0x5a,
};
/* `xz -c -6 --format=lzma`: the .lzma format of lzma_alone_encoder. */
static const uint8_t k_ref_alone[] = {
    0x5d, 0x00, 0x00, 0x80, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x34, 0x19,
    0x49, 0xee, 0x8d, 0xe9, 0x57, 0x3a, 0xcf, 0xae, 0x2b, 0xff, 0xff, 0xfb, 0xc5, 0x40, 0x00,
};

static const uint32_t k_checks[] = {WASMOS_LZMA_CHECK_NONE,
                                    WASMOS_LZMA_CHECK_CRC32,
                                    WASMOS_LZMA_CHECK_CRC64,
                                    WASMOS_LZMA_CHECK_SHA256};

/* Compresses `src` with the one-shot call into a malloc'd buffer of the
 * bound's size; returns it with its length in *len, or NULL. */
static uint8_t* compress_all(uint32_t preset, uint32_t check, const uint8_t* src, uint32_t n,
                             uint32_t* len) {
    const uint32_t cap = wasmos_lzma_bound(n);
    uint8_t* out = (uint8_t*)malloc(cap ? cap : 1u);
    if (!out || wasmos_lzma_compress(preset, check, src, n, out, cap, len) != WASMOS_ERR_NONE) {
        free(out);
        return NULL;
    }
    return out;
}

/* Decompresses through a stream with memory limit `memlimit` (0: the
 * default) in `in_step` / `out_step` sized pieces, passing
 * WASMOS_LZMA_FINISH with the last input; returns the last step's answer,
 * the bytes made in *made and consumed in *fed_out. */
static int32_t stream_decompress_fed(uint32_t memlimit, const uint8_t* z, uint32_t zlen,
                                     uint8_t* dst, uint32_t cap, uint32_t in_step,
                                     uint32_t out_step, uint32_t* made, uint32_t* fed_out) {
    wasmos_lzma_stream_t* s = NULL;
    int32_t rc = wasmos_lzma_decompress_new(&s);
    if (rc == WASMOS_ERR_NONE && memlimit != 0u)
        rc = wasmos_lzma_set_memlimit(s, memlimit);
    uint32_t fed = 0u;
    *made = 0u;
    while (rc == WASMOS_ERR_NONE) {
        uint32_t n = zlen - fed < in_step ? zlen - fed : in_step;
        uint32_t room = cap - *made < out_step ? cap - *made : out_step;
        uint32_t used = 0u, produced = 0u;
        uint32_t mode = fed + n == zlen ? WASMOS_LZMA_FINISH : WASMOS_LZMA_RUN;
        /* An empty input may be NULL, and NULL + 0 is undefined in C. */
        rc = wasmos_lzma_step(
            s, z ? z + fed : NULL, n, &used, dst ? dst + *made : NULL, room, &produced, mode);
        fed += used;
        *made += produced;
        if (rc == WASMOS_ERR_NONE && used == 0u && produced == 0u && room == 0u) {
            break;
        }
    }
    wasmos_lzma_free(s);
    if (fed_out)
        *fed_out = fed;
    return rc;
}

static int32_t stream_decompress(const uint8_t* z, uint32_t zlen, uint8_t* dst, uint32_t cap,
                                 uint32_t in_step, uint32_t out_step, uint32_t* made) {
    return stream_decompress_fed(0u, z, zlen, dst, cap, in_step, out_step, made, NULL);
}

/* Compresses through a stream at `preset` / `check` in `in_step` /
 * `out_step` sized pieces, RUN until the last input, then FINISH; returns
 * the last step's answer and the bytes in *made. */
static int32_t stream_compress(uint32_t preset, uint32_t check, const uint8_t* src, uint32_t n,
                               uint8_t* dst, uint32_t cap, uint32_t in_step, uint32_t out_step,
                               uint32_t* made) {
    wasmos_lzma_stream_t* s = NULL;
    int32_t rc = wasmos_lzma_compress_new(preset, check, &s);
    uint32_t fed = 0u;
    *made = 0u;
    while (rc == WASMOS_ERR_NONE) {
        uint32_t take = n - fed < in_step ? n - fed : in_step;
        uint32_t room = cap - *made < out_step ? cap - *made : out_step;
        uint32_t used = 0u, produced = 0u;
        uint32_t mode = fed + take == n ? WASMOS_LZMA_FINISH : WASMOS_LZMA_RUN;
        rc = wasmos_lzma_step(s,
                              src ? src + fed : NULL,
                              take,
                              &used,
                              dst ? dst + *made : NULL,
                              room,
                              &produced,
                              mode);
        fed += used;
        *made += produced;
        if (rc == WASMOS_ERR_NONE && room == 0u)
            break;
    }
    wasmos_lzma_free(s);
    return rc;
}

/* Several presets, every check, compressible and incompressible input:
 * each decompresses to the input and fits the bound; liblzma's own decoder
 * agrees. */
static int test_round_trip(void) {
    static uint8_t back[DATA_LEN];
    const uint8_t* inputs[] = {g_data, g_noise};
    const uint32_t presets[] = {0u, 1u, 6u, 0u | WASMOS_LZMA_EXTREME};
    for (uint32_t i = 0; i < 2u; ++i) {
        for (uint32_t p = 0; p < sizeof(presets) / sizeof(presets[0]); ++p) {
            for (uint32_t c = 0; c < sizeof(k_checks) / sizeof(k_checks[0]); ++c) {
                uint32_t zlen = 0u, n = 0u;
                uint8_t* z = compress_all(presets[p], k_checks[c], inputs[i], DATA_LEN, &zlen);
                if (!z)
                    return __LINE__;
                if (zlen > wasmos_lzma_bound(DATA_LEN))
                    return __LINE__;
                memset(back, 0, sizeof(back));
                if (wasmos_lzma_decompress(
                        z, zlen, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                        WASMOS_ERR_NONE ||
                    n != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                    return __LINE__;
                uint64_t limit = UINT64_MAX;
                size_t in_pos = 0u, out_pos = 0u;
                memset(back, 0, sizeof(back));
                if (lzma_stream_buffer_decode(
                        &limit, 0u, NULL, z, &in_pos, zlen, back, &out_pos, DATA_LEN) != LZMA_OK ||
                    in_pos != zlen || out_pos != DATA_LEN || memcmp(back, inputs[i], DATA_LEN) != 0)
                    return __LINE__;
                if (i == 0u && zlen * 2u > DATA_LEN)
                    return __LINE__;
                free(z);
            }
        }
    }
    return 0;
}

/* An empty input compresses to a stream of no block, which decodes to
 * nothing, as xz's does. */
static int test_empty(void) {
    uint8_t z[64];
    uint32_t zlen = 0u, n = 7u;
    if (wasmos_lzma_compress(6u, WASMOS_LZMA_CHECK_CRC64, NULL, 0u, z, sizeof(z), &zlen) !=
            WASMOS_ERR_NONE ||
        zlen != sizeof(k_ref_empty) || memcmp(z, k_ref_empty, zlen) != 0)
        return __LINE__;
    if (wasmos_lzma_decompress(z, zlen, NULL, 0u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (stream_decompress(k_ref_empty, sizeof(k_ref_empty), NULL, 0u, 5u, 0u, &n) !=
            WASMOS_LZMA_END ||
        n != 0u)
        return __LINE__;
    return 0;
}

/* Streams xz wrote decode, in one shot and streamed; the library writes
 * xz's single-threaded bytes; liblzma's own API (lzma_alone_*, lzma_raw_*
 * as zip method 14 uses it) works beside it. */
static int test_reference_interop(void) {
    uint8_t back[64];
    uint8_t z[256];
    uint32_t n = 0u, zlen = 0u;
    const struct {
        const uint8_t* z;
        uint32_t len;
    } refs[] = {
        {k_ref_hello_mt, sizeof(k_ref_hello_mt)},
        {k_ref_hello, sizeof(k_ref_hello)},
        {k_ref_hello_sha256, sizeof(k_ref_hello_sha256)},
    };
    for (uint32_t r = 0; r < sizeof(refs) / sizeof(refs[0]); ++r) {
        memset(back, 0, sizeof(back));
        if (wasmos_lzma_decompress(
                refs[r].z, refs[r].len, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_NONE ||
            n != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0)
            return __LINE__;
        for (uint32_t step = 1u; step <= 7u; step += 3u) {
            memset(back, 0, sizeof(back));
            if (stream_decompress(refs[r].z, refs[r].len, back, sizeof(back), step, step, &n) !=
                    WASMOS_LZMA_END ||
                n != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0)
                return __LINE__;
        }
    }
    /* A compressing stream at xz's defaults writes xz -T1's bytes, in any
     * step sizes. */
    for (uint32_t step = 1u; step <= 30u; step += 29u) {
        if (stream_compress(6u,
                            WASMOS_LZMA_CHECK_CRC64,
                            (const uint8_t*)k_hello,
                            HELLO_LEN,
                            z,
                            sizeof(z),
                            step,
                            step,
                            &zlen) != WASMOS_LZMA_END ||
            zlen != sizeof(k_ref_hello) || memcmp(z, k_ref_hello, zlen) != 0)
            return __LINE__;
    }
    if (stream_compress(6u,
                        WASMOS_LZMA_CHECK_SHA256,
                        (const uint8_t*)k_hello,
                        HELLO_LEN,
                        z,
                        sizeof(z),
                        64u,
                        64u,
                        &zlen) != WASMOS_LZMA_END ||
        zlen != sizeof(k_ref_hello_sha256) || memcmp(z, k_ref_hello_sha256, zlen) != 0)
        return __LINE__;
    /* The one-shot call writes a stream liblzma's decoder reads. */
    if (wasmos_lzma_compress(
            6u, WASMOS_LZMA_CHECK_CRC64, (const uint8_t*)k_hello, HELLO_LEN, z, sizeof(z), &zlen) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    uint64_t limit = UINT64_MAX;
    size_t in_pos = 0u, out_pos = 0u;
    if (lzma_stream_buffer_decode(
            &limit, 0u, NULL, z, &in_pos, zlen, back, &out_pos, sizeof(back)) != LZMA_OK ||
        out_pos != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0)
        return __LINE__;

    /* lzma_alone_encoder writes xz --format=lzma's bytes, which
     * lzma_alone_decoder reads; the flat API refuses them (no .xz magic). */
    lzma_options_lzma opt;
    if (lzma_lzma_preset(&opt, 6u))
        return __LINE__;
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_alone_encoder(&strm, &opt) != LZMA_OK)
        return __LINE__;
    strm.next_in = (const uint8_t*)k_hello;
    strm.avail_in = HELLO_LEN;
    strm.next_out = z;
    strm.avail_out = sizeof(z);
    if (lzma_code(&strm, LZMA_FINISH) != LZMA_STREAM_END ||
        sizeof(z) - strm.avail_out != sizeof(k_ref_alone) ||
        memcmp(z, k_ref_alone, sizeof(k_ref_alone)) != 0)
        return __LINE__;
    lzma_end(&strm);
    if (lzma_alone_decoder(&strm, UINT64_MAX) != LZMA_OK)
        return __LINE__;
    strm.next_in = k_ref_alone;
    strm.avail_in = sizeof(k_ref_alone);
    strm.next_out = back;
    strm.avail_out = sizeof(back);
    if (lzma_code(&strm, LZMA_FINISH) != LZMA_STREAM_END ||
        sizeof(back) - strm.avail_out != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    lzma_end(&strm);
    if (wasmos_lzma_decompress(k_ref_alone,
                               sizeof(k_ref_alone),
                               back,
                               sizeof(back),
                               WASMOS_LZMA_MEMLIMIT_DEFAULT,
                               &n) != WASMOS_ERR_LZMA_DATA ||
        n != 0u)
        return __LINE__;

    /* Raw LZMA1 with an end marker, as a zip entry of method 14 carries
     * it. */
    lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &opt}, {LZMA_VLI_UNKNOWN, NULL}};
    size_t raw_len = 0u;
    if (lzma_raw_buffer_encode(filters, NULL, g_data, 5000u, z, &raw_len, sizeof(z)) !=
        LZMA_BUF_ERROR)
        return __LINE__;
    static uint8_t raw[8192];
    static uint8_t raw_back[5000];
    raw_len = 0u;
    if (lzma_raw_buffer_encode(filters, NULL, g_data, 5000u, raw, &raw_len, sizeof(raw)) != LZMA_OK)
        return __LINE__;
    if (lzma_raw_decoder(&strm, filters) != LZMA_OK)
        return __LINE__;
    strm.next_in = raw;
    strm.avail_in = raw_len;
    strm.next_out = raw_back;
    strm.avail_out = sizeof(raw_back);
    lzma_ret ret = lzma_code(&strm, LZMA_RUN);
    if ((ret != LZMA_OK && ret != LZMA_STREAM_END) || strm.avail_out != 0u ||
        memcmp(raw_back, g_data, sizeof(raw_back)) != 0)
        return __LINE__;
    lzma_end(&strm);
    return 0;
}

/* Two streams back to back, with and without stream padding, decode to both
 * contents in one shot and streamed; what follows a stream decides whether
 * another begins. */
static int test_multi_stream(void) {
    /* Room beyond both contents: a streamed step that ends inside a stream
     * with a full output answers 0, not TRUNCATED. */
    static uint8_t back[DATA_LEN + HELLO_LEN + 16u];
    static uint8_t cat[2u * DATA_LEN];
    uint32_t len1 = 0u, len2 = 0u, n = 0u, fed = 0u;
    uint8_t* z1 = compress_all(1u, WASMOS_LZMA_CHECK_CRC32, g_data, DATA_LEN, &len1);
    uint8_t* z2 =
        compress_all(0u, WASMOS_LZMA_CHECK_SHA256, (const uint8_t*)k_hello, HELLO_LEN, &len2);
    if (!z1 || !z2 || len1 + 8u + len2 + 8u > sizeof(cat))
        return __LINE__;
    const uint32_t pads[] = {0u, 4u, 8u};
    for (uint32_t p = 0; p < sizeof(pads) / sizeof(pads[0]); ++p) {
        /* stream 1, padding, stream 2, padding */
        uint32_t total = 0u;
        memcpy(cat, z1, len1);
        total = len1;
        memset(cat + total, 0, pads[p]);
        total += pads[p];
        memcpy(cat + total, z2, len2);
        total += len2;
        memset(cat + total, 0, pads[p]);
        total += pads[p];
        memset(back, 0, sizeof(back));
        if (wasmos_lzma_decompress(
                cat, total, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_NONE ||
            n != DATA_LEN + HELLO_LEN || memcmp(back, g_data, DATA_LEN) != 0 ||
            memcmp(back + DATA_LEN, k_hello, HELLO_LEN) != 0)
            return __LINE__;
        const uint32_t steps[] = {1u, 7u, 333u, total};
        for (uint32_t s = 0; s < sizeof(steps) / sizeof(steps[0]); ++s) {
            memset(back, 0, sizeof(back));
            if (stream_decompress_fed(
                    0u, cat, total, back, sizeof(back), steps[s], 1000u, &n, &fed) !=
                    WASMOS_LZMA_END ||
                fed != total || n != DATA_LEN + HELLO_LEN ||
                memcmp(back + DATA_LEN, k_hello, HELLO_LEN) != 0)
                return __LINE__;
        }
        /* A one-shot output exactly one stream short. */
        if (wasmos_lzma_decompress(cat, total, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_LZMA_NO_SPACE ||
            n != 0u)
            return __LINE__;
        /* Every cut inside the second stream is TRUNCATED; a cut in the
         * padding before it that leaves a multiple of four is the end of
         * the input. */
        for (uint32_t cut = len1 + 1u; cut < len1 + pads[p] + len2; ++cut) {
            int32_t rc = wasmos_lzma_decompress(
                cat, cut, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
            int32_t want = cut <= len1 + pads[p]
                               ? ((cut - len1) % 4u == 0u ? WASMOS_ERR_NONE : WASMOS_ERR_LZMA_DATA)
                               : WASMOS_ERR_LZMA_TRUNCATED;
            if (rc != want || (rc == WASMOS_ERR_NONE && n != DATA_LEN) ||
                (rc != WASMOS_ERR_NONE && n != 0u))
                return __LINE__;
            if (stream_decompress(cat, cut, back, sizeof(back), 97u, 4096u, &n) !=
                (want == WASMOS_ERR_NONE ? WASMOS_LZMA_END : want))
                return __LINE__;
        }
    }

    /* Stream + junk: TRAILING in one shot, END with the junk unconsumed
     * streamed; zero padding before the junk is consumed. */
    for (uint32_t pad = 0u; pad <= 4u; pad += 4u) {
        const uint32_t total = len2 + pad + 4u;
        memcpy(cat, z2, len2);
        memset(cat + len2, 0, pad);
        memcpy(cat + len2 + pad, "junk", 4u);
        if (wasmos_lzma_decompress(
                cat, total, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_LZMA_TRAILING ||
            n != 0u)
            return __LINE__;
        if (stream_decompress_fed(0u, cat, total, back, sizeof(back), 3u, 64u, &n, &fed) !=
                WASMOS_LZMA_END ||
            fed != len2 + pad || n != HELLO_LEN)
            return __LINE__;
    }
    /* Padding of three bytes, then the end or another stream: DATA. */
    memcpy(cat, z2, len2);
    memset(cat + len2, 0, 3u);
    memcpy(cat + len2 + 3u, z2, len2);
    if (wasmos_lzma_decompress(
            cat, len2 + 3u, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_DATA ||
        wasmos_lzma_decompress(
            cat, 2u * len2 + 3u, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_DATA)
        return __LINE__;
    if (stream_decompress(cat, 2u * len2 + 3u, back, sizeof(back), 5u, 64u, &n) !=
        WASMOS_ERR_LZMA_DATA)
        return __LINE__;
    /* Stream + 0xFD alone: the next stream is cut short (TRUNCATED);
     * stream + 0xFD + bytes that are no stream header: DATA. */
    memcpy(cat, z2, len2);
    cat[len2] = 0xFDu;
    memcpy(cat + len2 + 1u, "notanxzheader", 13u);
    if (wasmos_lzma_decompress(
            cat, len2 + 1u, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_TRUNCATED ||
        wasmos_lzma_decompress(
            cat, len2 + 14u, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_DATA)
        return __LINE__;

    /* A RUN stream at a stream's end waits for what follows: the next
     * stream, then FINISH with nothing ends it. */
    wasmos_lzma_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u, total_made = 0u;
    if (wasmos_lzma_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_step(s, z2, len2, &used, back, sizeof(back), &made, WASMOS_LZMA_RUN) !=
            WASMOS_ERR_NONE ||
        used != len2 || made != HELLO_LEN)
        return __LINE__;
    total_made = made;
    if (wasmos_lzma_step(s,
                         NULL,
                         0u,
                         &used,
                         back + total_made,
                         sizeof(back) - total_made,
                         &made,
                         WASMOS_LZMA_RUN) != WASMOS_ERR_NONE ||
        made != 0u)
        return __LINE__;
    if (wasmos_lzma_step(s,
                         z2,
                         len2,
                         &used,
                         back + total_made,
                         sizeof(back) - total_made,
                         &made,
                         WASMOS_LZMA_RUN) != WASMOS_ERR_NONE ||
        used != len2 || made != HELLO_LEN)
        return __LINE__;
    total_made += made;
    if (wasmos_lzma_step(s,
                         NULL,
                         0u,
                         &used,
                         back + total_made,
                         sizeof(back) - total_made,
                         &made,
                         WASMOS_LZMA_FINISH) != WASMOS_LZMA_END ||
        memcmp(back + HELLO_LEN, k_hello, HELLO_LEN) != 0)
        return __LINE__;
    /* Ended: every later step answers END and moves nothing. */
    if (wasmos_lzma_step(s, z2, len2, &used, back, sizeof(back), &made, WASMOS_LZMA_RUN) !=
            WASMOS_LZMA_END ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_lzma_free(s);
    free(z1);
    free(z2);
    return 0;
}

static int test_bound(void) {
    if (wasmos_lzma_bound(0u) == 0u || wasmos_lzma_bound(0u) < sizeof(k_ref_empty))
        return __LINE__;
    if (wasmos_lzma_bound(DATA_LEN) <= DATA_LEN)
        return __LINE__;
    if (wasmos_lzma_bound(UINT32_MAX) != 0u)
        return __LINE__;
    /* Incompressible input at the bound fits. */
    uint32_t zlen = 0u;
    uint8_t* z = compress_all(9u, WASMOS_LZMA_CHECK_SHA256, g_noise, 3000u, &zlen);
    if (!z)
        return __LINE__;
    free(z);
    return 0;
}

/* Every prefix of a valid stream is TRUNCATED, in one shot and streamed. */
static int test_every_truncation(void) {
    static uint8_t back[DATA_LEN];
    uint32_t zlen = 0u, n = 7u;
    uint8_t* z = compress_all(0u, WASMOS_LZMA_CHECK_CRC64, g_data, 4000u, &zlen);
    if (!z)
        return __LINE__;
    if (wasmos_lzma_decompress(NULL, 0u, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_TRUNCATED ||
        n != 0u)
        return __LINE__;
    for (uint32_t cut = 1u; cut < zlen; ++cut) {
        n = 7u;
        if (wasmos_lzma_decompress(z, cut, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_LZMA_TRUNCATED ||
            n != 0u)
            return __LINE__;
        if (stream_decompress(z, cut, back, sizeof(back), 13u, 512u, &n) !=
            WASMOS_ERR_LZMA_TRUNCATED)
            return __LINE__;
    }
    free(z);
    return 0;
}

/* Recomputes the CRC32 of a stream header's flags (bytes 6..7, CRC at 8)
 * and of a stream footer's backward size and flags (footer bytes 4..9, CRC
 * at 0), after a test edited the flags. */
static void fix_stream_crcs(uint8_t* z, uint32_t len) {
    uint32_t crc = lzma_crc32(z + 6, 2u, 0u);
    memcpy(z + 8, &crc, 4u);
    uint8_t* footer = z + len - 12u;
    crc = lzma_crc32(footer + 4, 6u, 0u);
    memcpy(footer, &crc, 4u);
}

/* A corrupt magic, header, block, index or check value is DATA; an
 * unsupported check type is OPTIONS; no bit flip anywhere decodes to other
 * data. */
static int test_corrupt(void) {
    uint8_t z[sizeof(k_ref_hello)];
    uint8_t back[64];
    uint32_t n = 7u;
    memcpy(z, k_ref_hello, sizeof(z));
    z[0] = 0xFEu;
    if (wasmos_lzma_decompress(
            z, sizeof(z), back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_DATA ||
        n != 0u)
        return __LINE__;
    /* A bad check value: the block decodes, its CRC64 does not match. */
    memcpy(z, k_ref_hello, sizeof(z));
    z[REF_HELLO_CHECK] ^= 0x01u;
    if (wasmos_lzma_decompress(
            z, sizeof(z), back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_DATA ||
        n != 0u)
        return __LINE__;
    if (stream_decompress(z, sizeof(z), back, sizeof(back), 3u, 64u, &n) != WASMOS_ERR_LZMA_DATA)
        return __LINE__;
    /* Check type 5, reserved (8-byte check, as CRC64's), with valid header
     * and footer CRCs: liblzma cannot verify it, the library refuses it. */
    memcpy(z, k_ref_hello, sizeof(z));
    z[7] = 0x05u;
    z[sizeof(z) - 3u] = 0x05u;
    fix_stream_crcs(z, sizeof(z));
    if (wasmos_lzma_decompress(
            z, sizeof(z), back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_OPTIONS ||
        n != 0u)
        return __LINE__;
    if (stream_decompress(z, sizeof(z), back, sizeof(back), 1u, 64u, &n) != WASMOS_ERR_LZMA_OPTIONS)
        return __LINE__;
    /* A filter ID that does not exist (block header byte 2, 0x21 LZMA2),
     * header CRC32 recomputed: OPTIONS. */
    memcpy(z, k_ref_hello, sizeof(z));
    z[14] = 0x7Fu;
    uint32_t crc = lzma_crc32(z + 12, 4u * (z[12] + 1u) - 4u, 0u);
    memcpy(z + 12 + 4u * (z[12] + 1u) - 4u, &crc, 4u);
    if (wasmos_lzma_decompress(
            z, sizeof(z), back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
        WASMOS_ERR_LZMA_OPTIONS)
        return __LINE__;
    /* No single bit flip yields other data: each fails with a code of the
     * domain, or decodes to the original. One does decode, in liblzma as in
     * xz: bit 0 of byte 29, the LZMA2 chunk's compressed size, which then
     * spans the end marker after the chunk. */
    uint32_t decoded = 0u;
    for (uint32_t i = 0; i < sizeof(z) * 8u; ++i) {
        memcpy(z, k_ref_hello, sizeof(z));
        z[i / 8u] ^= (uint8_t)(1u << (i % 8u));
        n = 7u;
        memset(back, 0, sizeof(back));
        int32_t rc = wasmos_lzma_decompress(
            z, sizeof(z), back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n);
        if (rc == WASMOS_ERR_NONE) {
            if (n != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0)
                return __LINE__;
            ++decoded;
            continue;
        }
        if (n != 0u)
            return __LINE__;
        if (rc != WASMOS_ERR_LZMA_DATA && rc != WASMOS_ERR_LZMA_OPTIONS &&
            rc != WASMOS_ERR_LZMA_TRUNCATED && rc != WASMOS_ERR_LZMA_TRAILING &&
            rc != WASMOS_ERR_LZMA_NO_SPACE && rc != WASMOS_ERR_LZMA_TOO_LARGE)
            return __LINE__;
    }
    if (decoded != 1u)
        return __LINE__;
    return 0;
}

static int test_no_space(void) {
    static uint8_t back[DATA_LEN];
    uint32_t zlen = 0u, n = 7u;
    uint8_t* z = compress_all(1u, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, &zlen);
    if (!z)
        return __LINE__;
    if (wasmos_lzma_decompress(z, zlen, back, DATA_LEN - 1u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_lzma_decompress(z, zlen, NULL, 0u, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_lzma_decompress(z, zlen, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != DATA_LEN)
        return __LINE__;
    /* Compression into one byte less than its result. */
    uint8_t* small = (uint8_t*)malloc(zlen);
    n = 7u;
    if (!small ||
        wasmos_lzma_compress(1u, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, small, zlen - 1u, &n) !=
            WASMOS_ERR_LZMA_NO_SPACE ||
        n != 0u)
        return __LINE__;
    if (wasmos_lzma_compress(1u, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, small, zlen, &n) !=
            WASMOS_ERR_NONE ||
        n != zlen)
        return __LINE__;
    free(small);
    free(z);
    return 0;
}

/* Refused arguments answer WASMOS_INVAL with *out_len zeroed. */
static int test_invalid(void) {
    uint8_t z[256];
    uint32_t n = 7u;
    wasmos_lzma_stream_t* s = (wasmos_lzma_stream_t*)1;
    if (wasmos_lzma_compress(10u, WASMOS_LZMA_CHECK_CRC64, g_data, 10u, z, sizeof(z), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_compress(0x40000000u, WASMOS_LZMA_CHECK_CRC64, g_data, 10u, z, sizeof(z), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_compress(6u, 2u, g_data, 10u, z, sizeof(z), &n) != WASMOS_INVAL || n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_compress(6u, WASMOS_LZMA_CHECK_CRC64, NULL, 10u, z, sizeof(z), &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_compress(6u, WASMOS_LZMA_CHECK_CRC64, g_data, 10u, NULL, 10u, &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    if (wasmos_lzma_compress(6u, WASMOS_LZMA_CHECK_CRC64, g_data, 10u, z, sizeof(z), NULL) !=
        WASMOS_INVAL)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_decompress(k_ref_hello, sizeof(k_ref_hello), z, sizeof(z), 0u, &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    n = 7u;
    if (wasmos_lzma_decompress(NULL, 4u, z, sizeof(z), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_INVAL ||
        n != 0u)
        return __LINE__;
    if (wasmos_lzma_decompress(
            k_ref_hello, sizeof(k_ref_hello), z, sizeof(z), WASMOS_LZMA_MEMLIMIT_DEFAULT, NULL) !=
        WASMOS_INVAL)
        return __LINE__;
    if (wasmos_lzma_compress_new(10u, WASMOS_LZMA_CHECK_CRC64, &s) != WASMOS_INVAL || s != NULL)
        return __LINE__;
    s = (wasmos_lzma_stream_t*)1;
    if (wasmos_lzma_compress_new(6u, 3u, &s) != WASMOS_INVAL || s != NULL)
        return __LINE__;
    if (wasmos_lzma_compress_new(6u, WASMOS_LZMA_CHECK_CRC64, NULL) != WASMOS_INVAL ||
        wasmos_lzma_decompress_new(NULL) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_lzma_set_memlimit(NULL, 1u << 20) != WASMOS_INVAL)
        return __LINE__;
    wasmos_lzma_free(NULL);
    return 0;
}

/* Streams in small steps, and a flush whose output decodes to all input
 * so far. */
static int test_streams(void) {
    static uint8_t z[DATA_LEN + 4096u];
    static uint8_t back[DATA_LEN];
    uint32_t zlen = 0u, n = 0u;
    if (stream_compress(
            1u, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, z, sizeof(z), 1000u, 77u, &zlen) !=
        WASMOS_LZMA_END)
        return __LINE__;
    if (wasmos_lzma_decompress(z, zlen, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    memset(back, 0, sizeof(back));
    if (stream_decompress(z, zlen, back, DATA_LEN, 333u, 1000u, &n) != WASMOS_LZMA_END ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;

    /* RUN 10 000 bytes, FLUSH up to the half in 50-byte output steps: a
     * decompressing stream handed the output so far yields every byte so
     * far; then RUN and FINISH the rest, and the whole decodes. */
    wasmos_lzma_stream_t* s = NULL;
    uint32_t used = 0u, made = 0u;
    const uint32_t half = DATA_LEN / 2u;
    if (wasmos_lzma_compress_new(1u, WASMOS_LZMA_CHECK_CRC64, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_step(s, g_data, 10000u, &used, z, sizeof(z), &made, WASMOS_LZMA_RUN) !=
            WASMOS_ERR_NONE ||
        used != 10000u)
        return __LINE__;
    uint32_t fed = used;
    zlen = made;
    int32_t rc;
    do {
        rc = wasmos_lzma_step(
            s, g_data + fed, half - fed, &used, z + zlen, 50u, &made, WASMOS_LZMA_FLUSH);
        fed += used;
        zlen += made;
    } while (rc == WASMOS_ERR_NONE && made == 50u);
    if (rc != WASMOS_ERR_NONE || fed != half)
        return __LINE__;
    wasmos_lzma_stream_t* d = NULL;
    uint32_t dused = 0u, dmade = 0u;
    memset(back, 0, sizeof(back));
    if (wasmos_lzma_decompress_new(&d) != WASMOS_ERR_NONE ||
        wasmos_lzma_step(d, z, zlen, &dused, back, sizeof(back), &dmade, WASMOS_LZMA_RUN) !=
            WASMOS_ERR_NONE ||
        dused != zlen || dmade != half || memcmp(back, g_data, half) != 0)
        return __LINE__;
    wasmos_lzma_free(d);
    if (wasmos_lzma_step(s,
                         g_data + fed,
                         DATA_LEN - fed,
                         &used,
                         z + zlen,
                         sizeof(z) - zlen,
                         &made,
                         WASMOS_LZMA_RUN) != WASMOS_ERR_NONE ||
        used != DATA_LEN - fed)
        return __LINE__;
    zlen += made;
    if (wasmos_lzma_step(
            s, NULL, 0u, &used, z + zlen, sizeof(z) - zlen, &made, WASMOS_LZMA_FINISH) !=
        WASMOS_LZMA_END)
        return __LINE__;
    zlen += made;
    wasmos_lzma_free(s);
    memset(back, 0, sizeof(back));
    if (wasmos_lzma_decompress(z, zlen, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != DATA_LEN || memcmp(back, g_data, DATA_LEN) != 0)
        return __LINE__;
    return 0;
}

/* The sequencing a compressing stream enforces and what refused steps
 * answer: none of them moves anything. */
static int test_stream_refusals(void) {
    static uint8_t z[8192];
    uint32_t used = 9u, made = 9u;
    wasmos_lzma_stream_t* s = NULL;
    if (wasmos_lzma_step(NULL, NULL, 0u, &used, NULL, 0u, &made, WASMOS_LZMA_RUN) != WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    if (wasmos_lzma_compress_new(0u, WASMOS_LZMA_CHECK_CRC32, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_set_memlimit(s, 1u << 20) != WASMOS_INVAL)
        return __LINE__;
    if (wasmos_lzma_step(s, g_data, 100u, &used, z, sizeof(z), &made, 3u) != WASMOS_INVAL ||
        wasmos_lzma_step(s, g_data, 100u, NULL, z, sizeof(z), &made, 0u) != WASMOS_INVAL ||
        wasmos_lzma_step(s, NULL, 100u, &used, z, sizeof(z), &made, 0u) != WASMOS_INVAL ||
        wasmos_lzma_step(s, g_data, 100u, &used, NULL, 10u, &made, 0u) != WASMOS_INVAL)
        return __LINE__;
    /* No output room: a FINISH step moves nothing and answers 0, but
     * commits the stream to finishing 2000 bytes. */
    if (wasmos_lzma_step(s, g_data, 2000u, &used, NULL, 0u, &made, WASMOS_LZMA_FINISH) !=
            WASMOS_ERR_NONE ||
        used != 0u || made != 0u)
        return __LINE__;
    /* RUN, fewer bytes or more bytes after FINISH: INVAL. */
    if (wasmos_lzma_step(s, g_data, 2000u, &used, z, sizeof(z), &made, WASMOS_LZMA_RUN) !=
            WASMOS_INVAL ||
        wasmos_lzma_step(s, g_data, 1999u, &used, z, sizeof(z), &made, WASMOS_LZMA_FINISH) !=
            WASMOS_INVAL ||
        wasmos_lzma_step(s, g_data, 2001u, &used, z, sizeof(z), &made, WASMOS_LZMA_FINISH) !=
            WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    /* The covered bytes in 20-byte output steps, until the stream ends. */
    uint32_t fed = 0u, zlen = 0u;
    int32_t rc;
    do {
        rc = wasmos_lzma_step(
            s, g_data + fed, 2000u - fed, &used, z + zlen, 20u, &made, WASMOS_LZMA_FINISH);
        fed += used;
        zlen += made;
    } while (rc == WASMOS_ERR_NONE);
    if (rc != WASMOS_LZMA_END || fed != 2000u)
        return __LINE__;
    /* Ended: new input after FINISH is refused by the ended stream's
     * answer, not spun on. */
    if (wasmos_lzma_step(s, g_data, 10u, &used, z, sizeof(z), &made, WASMOS_LZMA_FINISH) !=
            WASMOS_LZMA_END ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_lzma_free(s);
    uint8_t back[2000];
    uint32_t n = 0u;
    if (wasmos_lzma_decompress(z, zlen, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != 2000u || memcmp(back, g_data, 2000u) != 0)
        return __LINE__;

    /* After FINISH covered 2000 bytes and some were consumed, a step that
     * hands new input beyond the rest is INVAL. */
    if (wasmos_lzma_compress_new(0u, WASMOS_LZMA_CHECK_CRC32, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_step(s, g_data, 2000u, &used, z, 10u, &made, WASMOS_LZMA_FINISH) !=
        WASMOS_ERR_NONE)
        return __LINE__;
    fed = used;
    if (wasmos_lzma_step(
            s, g_data + fed, 2000u - fed + 1u, &used, z, sizeof(z), &made, WASMOS_LZMA_FINISH) !=
            WASMOS_INVAL ||
        used != 0u || made != 0u)
        return __LINE__;
    wasmos_lzma_free(s);

    /* A FLUSH covers its step's input: a later step that hands fewer of
     * those bytes is INVAL; bytes beyond them are compressed after it. */
    if (wasmos_lzma_compress_new(0u, WASMOS_LZMA_CHECK_CRC32, &s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_step(s, g_noise, 6000u, &used, z, 16u, &made, WASMOS_LZMA_FLUSH) !=
            WASMOS_ERR_NONE ||
        made != 16u)
        return __LINE__;
    fed = used;
    if (6000u - fed > 0u &&
        wasmos_lzma_step(
            s, g_noise + fed, 6000u - fed - 1u, &used, z, sizeof(z), &made, WASMOS_LZMA_RUN) !=
            WASMOS_INVAL)
        return __LINE__;
    zlen = 16u;
    if (wasmos_lzma_step(s,
                         g_noise + fed,
                         7000u - fed,
                         &used,
                         z + zlen,
                         sizeof(z) - zlen,
                         &made,
                         WASMOS_LZMA_RUN) != WASMOS_ERR_NONE ||
        fed + used != 7000u)
        return __LINE__;
    zlen += made;
    if (wasmos_lzma_step(
            s, NULL, 0u, &used, z + zlen, sizeof(z) - zlen, &made, WASMOS_LZMA_FINISH) !=
        WASMOS_LZMA_END)
        return __LINE__;
    zlen += made;
    wasmos_lzma_free(s);
    static uint8_t back7[7000];
    if (wasmos_lzma_decompress(z, zlen, back7, sizeof(back7), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != 7000u || memcmp(back7, g_noise, 7000u) != 0)
        return __LINE__;

    /* A decompressing stream after a step: the memory limit is fixed. */
    if (wasmos_lzma_decompress_new(&s) != WASMOS_ERR_NONE)
        return __LINE__;
    if (wasmos_lzma_step(s, k_ref_hello, 6u, &used, back, sizeof(back), &made, WASMOS_LZMA_RUN) !=
            WASMOS_ERR_NONE ||
        wasmos_lzma_set_memlimit(s, 1u << 20) != WASMOS_INVAL)
        return __LINE__;
    wasmos_lzma_free(s);
    if (wasmos_lzma_decompress_new(&s) != WASMOS_ERR_NONE ||
        wasmos_lzma_set_memlimit(s, 0u) != WASMOS_INVAL)
        return __LINE__;
    wasmos_lzma_free(s);
    return 0;
}

/* Rewrites the LZMA2 dictionary size in the first block header of the
 * stream `z` -- the size is one property byte, so the header keeps its size
 * and the index still matches -- with the header's CRC32 recomputed. */
static int set_dict_size(uint8_t* z, uint32_t dict_size) {
    lzma_filter filters[LZMA_FILTERS_MAX + 1];
    lzma_block block;
    memset(&block, 0, sizeof(block));
    block.version = 1u;
    block.check = (lzma_check)(z[7] & 0x0Fu);
    block.filters = filters;
    block.header_size = lzma_block_header_size_decode(z[12]);
    if (lzma_block_header_decode(&block, NULL, z + 12) != LZMA_OK)
        return -1;
    ((lzma_options_lzma*)filters[0].options)->dict_size = dict_size;
    lzma_ret ret = lzma_block_header_encode(&block, z + 12);
    lzma_filters_free(filters, NULL);
    return ret == LZMA_OK ? 0 : -1;
}

/* The decoder allocates within its memory limit: a stream whose block
 * header asks for a dictionary beyond it is TOO_LARGE before any large
 * allocation, in one shot, streamed in small steps, and in the second
 * stream of a sequence. */
static int test_memory_limit(void) {
    static uint8_t back[DATA_LEN + HELLO_LEN];
    uint32_t zlen = 0u, n = 0u;
    /* Preset 6: an 8 MiB dictionary, which the decoder allocates whole. */
    uint8_t* z6 = compress_all(6u, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, &zlen);
    if (!z6)
        return __LINE__;
    g_largest_alloc = 0u;
    if (wasmos_lzma_decompress(z6, zlen, back, DATA_LEN, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != DATA_LEN)
        return __LINE__;
    if (g_largest_alloc < (8u << 20) || g_largest_alloc > (9u << 20))
        return __LINE__;
    /* A 4 MiB limit refuses it before the dictionary is allocated. */
    g_largest_alloc = 0u;
    n = 7u;
    if (wasmos_lzma_decompress(z6, zlen, back, DATA_LEN, 4u << 20, &n) !=
            WASMOS_ERR_LZMA_TOO_LARGE ||
        n != 0u)
        return __LINE__;
    if (g_largest_alloc > (1u << 20))
        return __LINE__;
    g_largest_alloc = 0u;
    if (stream_decompress_fed(4u << 20, z6, zlen, back, DATA_LEN, 7u, 1000u, &n, NULL) !=
            WASMOS_ERR_LZMA_TOO_LARGE ||
        g_largest_alloc > (1u << 20))
        return __LINE__;

    /* A preset-0 stream whose header asks for a 1.5 GiB dictionary: refused
     * under the default limit, at every input step size. */
    uint32_t hlen = 0u;
    uint8_t* hostile =
        compress_all(0u, WASMOS_LZMA_CHECK_CRC64, (const uint8_t*)k_hello, HELLO_LEN, &hlen);
    if (!hostile || set_dict_size(hostile, 1536u << 20) != 0)
        return __LINE__;
    g_largest_alloc = 0u;
    n = 7u;
    if (wasmos_lzma_decompress(
            hostile, hlen, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_LZMA_TOO_LARGE ||
        n != 0u || g_largest_alloc > (1u << 20))
        return __LINE__;
    for (uint32_t step = 1u; step <= 5u; ++step) {
        g_largest_alloc = 0u;
        if (stream_decompress_fed(0u, hostile, hlen, back, sizeof(back), step, 64u, &n, NULL) !=
                WASMOS_ERR_LZMA_TOO_LARGE ||
            g_largest_alloc > (1u << 20))
            return __LINE__;
    }
    /* The same header with the dictionary set back decodes: the edit is
     * what the limit refuses. */
    if (set_dict_size(hostile, 256u << 10) != 0 ||
        wasmos_lzma_decompress(
            hostile, hlen, back, sizeof(back), WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
            WASMOS_ERR_NONE ||
        n != HELLO_LEN)
        return __LINE__;

    /* A preset-0 stream, then the preset-6 one, under a 4 MiB limit: the
     * first decodes, the second is refused. */
    uint32_t len0 = 0u;
    uint8_t* z0 =
        compress_all(0u, WASMOS_LZMA_CHECK_CRC32, (const uint8_t*)k_hello, HELLO_LEN, &len0);
    uint8_t* seq = (uint8_t*)malloc(len0 + zlen);
    if (!z0 || !seq)
        return __LINE__;
    memcpy(seq, z0, len0);
    memcpy(seq + len0, z6, zlen);
    g_largest_alloc = 0u;
    if (stream_decompress_fed(
            4u << 20, seq, len0 + zlen, back, sizeof(back), 5u, 4096u, &n, NULL) !=
            WASMOS_ERR_LZMA_TOO_LARGE ||
        n != HELLO_LEN || memcmp(back, k_hello, HELLO_LEN) != 0 || g_largest_alloc > (1u << 20))
        return __LINE__;
    if (wasmos_lzma_decompress(seq, len0 + zlen, back, sizeof(back), 4u << 20, &n) !=
        WASMOS_ERR_LZMA_TOO_LARGE)
        return __LINE__;
    free(seq);
    free(z0);
    free(hostile);
    free(z6);
    return 0;
}

/* A FINISH passed while a FLUSH is pending locks the stream into finishing
 * at once, as wasmos/liblzma.h states: it covers its step's input, so a
 * later RUN or FLUSH step, or one handing other than the covered bytes not
 * yet consumed, is refused -- also when the FINISH step's output was full. */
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
        wasmos_lzma_stream_t* s = NULL;
        uint32_t used = 0u, made = 0u;
        if (wasmos_lzma_compress_new(0u, WASMOS_LZMA_CHECK_CRC64, &s) != WASMOS_ERR_NONE)
            return __LINE__;
        /* The flush stops when the 10-byte output fills: it has more to
         * write, and here input not yet consumed. */
        if (wasmos_lzma_step(s, both, wide, &used, zz, 10u, &made, WASMOS_LZMA_FLUSH) !=
                WASMOS_ERR_NONE ||
            used == wide || made != 10u)
            return __LINE__;
        uint32_t taken = used, zlen = made;
        /* FINISH over the rest, with 10 bytes of room (it writes more of
         * the flush) or none. */
        if (wasmos_lzma_step(
                s, both + taken, wide - taken, &used, zz + zlen, room, &made, WASMOS_LZMA_FINISH) !=
                WASMOS_ERR_NONE ||
            made != room || used == wide - taken)
            return __LINE__;
        taken += used;
        zlen += made;
        const uint32_t rest = wide - taken;
        const struct {
            uint32_t len;
            uint32_t mode;
        } refused[] = {
            {rest, WASMOS_LZMA_RUN},
            {rest + 16u, WASMOS_LZMA_RUN},
            {rest, WASMOS_LZMA_FLUSH},
            {rest + 1u, WASMOS_LZMA_FINISH},
            {rest - 1u, WASMOS_LZMA_FINISH},
        };
        for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
            used = 9u;
            made = 9u;
            if (wasmos_lzma_step(s,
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
            rc = wasmos_lzma_step(s,
                                  both + taken,
                                  wide - taken,
                                  &used,
                                  zz + zlen,
                                  wide - zlen,
                                  &made,
                                  WASMOS_LZMA_FINISH);
            taken += used;
            zlen += made;
        } while (rc == WASMOS_ERR_NONE);
        wasmos_lzma_free(s);
        uint32_t n = 0u;
        if (rc != WASMOS_LZMA_END || taken != wide ||
            wasmos_lzma_decompress(zz, zlen, again, wide, WASMOS_LZMA_MEMLIMIT_DEFAULT, &n) !=
                WASMOS_ERR_NONE ||
            n != wide || memcmp(again, both, wide) != 0)
            return __LINE__;
    }
    free(both);
    free(zz);
    free(again);
    return 0;
}

/* The bytes live at once, against wasmos/liblzma.h's "Memory": a decoder
 * holds about its stream's dictionary plus DECODER_EXTRA, within liblzma's
 * own estimate (lzma_easy_decoder_memusage); the next stream of a sequence
 * starts after the previous one's decoder state is reset, so two preset-6
 * streams peak as one; an encoder stays within lzma_easy_encoder_memusage
 * and the header's figures. Nothing stays live after. */
#define DECODER_EXTRA (64u << 10)
static int test_peak_memory(void) {
    static uint8_t back[2u * DATA_LEN];
    const size_t live = g_live;
    const struct {
        uint32_t preset;
        size_t dict;
        size_t encoder_max;
    } presets[] = {
        {0u, 256u << 10, (2u << 20) + (768u << 10)},
        {6u, 8u << 20, 94u << 20},
    };
    for (size_t i = 0; i < sizeof(presets) / sizeof(presets[0]); ++i) {
        uint32_t zlen = 0u, n = 0u;
        alloc_reset();
        uint8_t* z =
            compress_all(presets[i].preset, WASMOS_LZMA_CHECK_CRC64, g_data, DATA_LEN, &zlen);
        size_t encoder = g_peak_live - live;
        if (!z || encoder > presets[i].encoder_max ||
            encoder > lzma_easy_encoder_memusage(presets[i].preset) || g_live != live) {
            fprintf(stderr, "preset %u encoder peak %zu\n", presets[i].preset, encoder);
            return __LINE__;
        }
        static uint8_t two[2u * DATA_LEN];
        if (2u * zlen > sizeof(two))
            return __LINE__;
        memcpy(two, z, zlen);
        memcpy(two + zlen, z, zlen);
        free(z);
        for (int k = 1; k <= 2; ++k) {
            alloc_reset();
            if (wasmos_lzma_decompress(two,
                                       (uint32_t)k * zlen,
                                       back,
                                       sizeof(back),
                                       WASMOS_LZMA_MEMLIMIT_DEFAULT,
                                       &n) != WASMOS_ERR_NONE ||
                n != (uint32_t)k * DATA_LEN)
                return __LINE__;
            size_t decoder = g_peak_live - live;
            if (decoder > presets[i].dict + DECODER_EXTRA ||
                decoder > lzma_easy_decoder_memusage(presets[i].preset) || g_live != live) {
                fprintf(stderr,
                        "preset %u streams %d decoder peak %zu\n",
                        presets[i].preset,
                        k,
                        decoder);
                return __LINE__;
            }
            for (uint32_t step = 1u; step <= 4093u; step += 4092u) {
                alloc_reset();
                if (stream_decompress(
                        two, (uint32_t)k * zlen, back, sizeof(back), step, 4096u, &n) !=
                        WASMOS_LZMA_END ||
                    n != (uint32_t)k * DATA_LEN ||
                    g_peak_live - live > presets[i].dict + DECODER_EXTRA || g_live != live) {
                    fprintf(stderr,
                            "preset %u streams %d step %u decoder peak %zu\n",
                            presets[i].preset,
                            k,
                            step,
                            g_peak_live - live);
                    return __LINE__;
                }
            }
        }
    }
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
        WASMOS_TEST_CASE(test_multi_stream),
        WASMOS_TEST_CASE(test_bound),
        WASMOS_TEST_CASE(test_every_truncation),
        WASMOS_TEST_CASE(test_corrupt),
        WASMOS_TEST_CASE(test_no_space),
        WASMOS_TEST_CASE(test_invalid),
        WASMOS_TEST_CASE(test_streams),
        WASMOS_TEST_CASE(test_stream_refusals),
        WASMOS_TEST_CASE(test_memory_limit),
        WASMOS_TEST_CASE(test_finish_during_flush),
        WASMOS_TEST_CASE(test_peak_memory),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
