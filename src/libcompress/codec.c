/* codec.c - the streams of wasmos/libcompress.h over the codec libraries'
 * own streams: wasmos/libz.h (deflate, zlib, gzip), wasmos/libzstd.h,
 * wasmos/libbz2.h and wasmos/liblzma.h (.xz), and liblzma's lzma.h for the
 * .lzma format and zip method 14, which wasmos/liblzma.h does not cover.
 * Every codec answer is mapped to a WASMOS_ERR_COMPRESS_* code here.
 *
 * The zip codec streams (zip_codec.c) decode entries through these streams
 * too, so a zip entry and a stream of the same method decode alike, under
 * the same memory limit. */

#include "libcompress_internal.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libz.h"
#ifdef HAVE_ZSTD
#include "wasmos/libzstd.h"
#endif
#ifdef HAVE_BZIP2
#include "wasmos/libbz2.h"
#endif
#ifdef HAVE_LZMA
#include "wasmos/liblzma.h"
#endif

/* The allocator of liblzma's .lzma coders (lzma_stream.allocator): libc's
 * malloc and free, unless LIBCOMPRESS_MALLOC and LIBCOMPRESS_FREE name
 * others -- tests/unit/test_libcompress.c compiles this file with a pair
 * that records allocation sizes. */
#ifdef LIBCOMPRESS_MALLOC
void* LIBCOMPRESS_MALLOC(size_t size);
void LIBCOMPRESS_FREE(void* ptr);
#else
#define LIBCOMPRESS_MALLOC malloc
#define LIBCOMPRESS_FREE free
#endif

/* A bzip2 decoder's memory per level: 4 bytes per block byte (100 000 per
 * level) plus its tables (wasmos/libbz2.h, "Memory"). */
#define LC_BZ2_BYTES_PER_LEVEL 400000u
#define LC_BZ2_TABLES (64u << 10)

/* The levels a method takes, WASMOS_COMPRESS_LEVEL_DEFAULT aside. */
#define LC_Z_LEVEL_MAX 9
#define LC_BZ2_LEVEL_MIN 1
#define LC_BZ2_LEVEL_MAX 9
#define LC_BZ2_LEVEL_DEFAULT 9
#define LC_XZ_PRESET_MAX 9
#define LC_XZ_PRESET_DEFAULT 6

/* The size of zip method 14's header (APPNOTE 5.8.8: version, properties
 * size, properties) and of .lzma's (properties, uncompressed size). */
#define LC_ZIP_LZMA_HEADER 9u
#define LC_LZMA_ALONE_HEADER 13u
#define LC_LZMA_PROPS 5u

int lc_method_carried(uint32_t method) {
    return (wasmos_compress_methods() & (1u << method)) != 0u;
}

uint32_t wasmos_compress_methods(void) {
    uint32_t methods = (1u << WASMOS_COMPRESS_DEFLATE) | (1u << WASMOS_COMPRESS_ZLIB) |
                       (1u << WASMOS_COMPRESS_GZIP);
#ifdef HAVE_ZSTD
    methods |= 1u << WASMOS_COMPRESS_ZSTD;
#endif
#ifdef HAVE_BZIP2
    methods |= 1u << WASMOS_COMPRESS_BZIP2;
#endif
#ifdef HAVE_LZMA
    methods |= (1u << WASMOS_COMPRESS_XZ) | (1u << WASMOS_COMPRESS_LZMA);
#endif
    return methods;
}

/* A NULL buffer is a valid empty one only. */
static int lc_buffer_ok(const void* buf, uint32_t len) {
    return buf != NULL || len == 0u;
}

/* The compress code of a codec library's answer: 0 and END pass, as do the
 * transport codes (WASMOS_INVAL, WASMOS_NOMEM). The codecs' TRAILING never
 * comes from a stream, NO_SPACE only from their one-shot calls. */
static int32_t lc_from_codec(int32_t rc) {
    switch (rc) {
    case WASMOS_ERR_ZLIB_DATA:
    case WASMOS_ERR_ZLIB_DICTIONARY:
    case WASMOS_ERR_ZSTD_DATA:
    case WASMOS_ERR_ZSTD_DICTIONARY:
    case WASMOS_ERR_BZIP2_DATA:
    case WASMOS_ERR_LZMA_DATA:
    case WASMOS_ERR_LZMA_OPTIONS:
        return WASMOS_ERR_COMPRESS_DATA;
    case WASMOS_ERR_ZLIB_TRUNCATED:
    case WASMOS_ERR_ZSTD_TRUNCATED:
    case WASMOS_ERR_BZIP2_TRUNCATED:
    case WASMOS_ERR_LZMA_TRUNCATED:
        return WASMOS_ERR_COMPRESS_TRUNCATED;
    case WASMOS_ERR_ZLIB_TRAILING:
    case WASMOS_ERR_BZIP2_TRAILING:
    case WASMOS_ERR_LZMA_TRAILING:
        return WASMOS_ERR_COMPRESS_TRAILING;
    case WASMOS_ERR_ZLIB_NO_SPACE:
    case WASMOS_ERR_ZSTD_NO_SPACE:
    case WASMOS_ERR_BZIP2_NO_SPACE:
    case WASMOS_ERR_LZMA_NO_SPACE:
        return WASMOS_ERR_COMPRESS_NO_SPACE;
    case WASMOS_ERR_ZSTD_TOO_LARGE:
    case WASMOS_ERR_BZIP2_TOO_LARGE:
    case WASMOS_ERR_LZMA_TOO_LARGE:
        return WASMOS_ERR_COMPRESS_TOO_LARGE;
    case WASMOS_ERR_ZLIB_FAILED:
    case WASMOS_ERR_ZSTD_FAILED:
    case WASMOS_ERR_ZSTD_SIZE_UNKNOWN:
    case WASMOS_ERR_BZIP2_FAILED:
    case WASMOS_ERR_LZMA_FAILED:
        return WASMOS_ERR_COMPRESS_FAILED;
    default:
        return rc;
    }
}

int32_t wasmos_compress_detect(const uint8_t* buf, uint32_t len) {
    static const uint8_t k_gzip[] = {0x1fu, 0x8bu};
    static const uint8_t k_zstd[] = {0x28u, 0xb5u, 0x2fu, 0xfdu};
    static const uint8_t k_xz[] = {0xfdu, 0x37u, 0x7au, 0x58u, 0x5au, 0x00u};
    static const uint8_t k_bzip2[] = {'B', 'Z', 'h'};
    static const struct {
        const uint8_t* magic;
        uint32_t len;
        uint32_t method;
    } k_magics[] = {
        {k_gzip, sizeof(k_gzip), WASMOS_COMPRESS_GZIP},
        {k_zstd, sizeof(k_zstd), WASMOS_COMPRESS_ZSTD},
        {k_xz, sizeof(k_xz), WASMOS_COMPRESS_XZ},
        {k_bzip2, sizeof(k_bzip2), WASMOS_COMPRESS_BZIP2},
    };
    if (!lc_buffer_ok(buf, len)) {
        return WASMOS_INVAL;
    }
    int prefix = 0; /* the bytes begin a magic they are too few to hold */
    for (size_t i = 0; i < sizeof(k_magics) / sizeof(k_magics[0]); ++i) {
        uint32_t n = len < k_magics[i].len ? len : k_magics[i].len;
        if (n == 0u || memcmp(buf, k_magics[i].magic, n) != 0) {
            continue;
        }
        if (n < k_magics[i].len) {
            prefix = 1;
            continue;
        }
        if (k_magics[i].method != WASMOS_COMPRESS_BZIP2) {
            return (int32_t)k_magics[i].method;
        }
        /* "BZh" and the block size digit, '1'..'9'. */
        if (len == 3u) {
            prefix = 1;
        } else if (buf[3] >= '1' && buf[3] <= '9') {
            return (int32_t)WASMOS_COMPRESS_BZIP2;
        }
    }
    /* A zlib header (RFC 1950 2.2): CM 8 (deflate), CINFO at most 7 (a window
     * of at most 32 KiB), and CMF * 256 + FLG a multiple of 31. zstd's first
     * byte, 0x28, is such a CMF (CM 8, CINFO 2); a whole zstd magic is matched
     * above first, and its first two bytes fail the check (0x28b5 % 31 = 5),
     * so they stay a prefix of the zstd magic. gzip's, xz's and bzip2's first
     * bytes have no CM 8. */
    if (len >= 1u && (buf[0] & 0x0fu) == 8u && (buf[0] >> 4) <= 7u) {
        if (len == 1u) {
            prefix = 1;
        } else if ((((uint32_t)buf[0] << 8) | buf[1]) % 31u == 0u) {
            return (int32_t)WASMOS_COMPRESS_ZLIB;
        }
    }
    return prefix || len == 0u ? WASMOS_ERR_COMPRESS_TRUNCATED : WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT;
}

uint32_t wasmos_compress_bound(uint32_t method, uint32_t len) {
    if (method == WASMOS_COMPRESS_AUTO || method > WASMOS_COMPRESS_LZMA ||
        !lc_method_carried(method)) {
        return 0u;
    }
    switch (method) {
    case WASMOS_COMPRESS_DEFLATE:
        return wasmos_z_bound(WASMOS_Z_DEFLATE, len);
    case WASMOS_COMPRESS_ZLIB:
        return wasmos_z_bound(WASMOS_Z_ZLIB, len);
    case WASMOS_COMPRESS_GZIP:
        return wasmos_z_bound(WASMOS_Z_GZIP, len);
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        return wasmos_zstd_bound(len);
#endif
#ifdef HAVE_BZIP2
    case WASMOS_COMPRESS_BZIP2:
        return wasmos_bz2_bound(len);
#endif
#ifdef HAVE_LZMA
    case WASMOS_COMPRESS_XZ:
        return wasmos_lzma_bound(len);
#endif
    default:
        return 0u;
    }
}

/* ---- the .lzma format and zip method 14, over lzma.h ---------------------- */

#ifdef HAVE_LZMA
static void* lc_lzma_alloc(void* opaque, size_t nmemb, size_t size) {
    (void)opaque;
    if (size != 0u && nmemb > SIZE_MAX / size) {
        return NULL;
    }
    size_t bytes = nmemb * size;
    /* liblzma takes NULL for a failure, which malloc(0) may answer. */
    return LIBCOMPRESS_MALLOC(bytes != 0u ? bytes : 1u);
}

static void lc_lzma_free(void* opaque, void* ptr) {
    (void)opaque;
    LIBCOMPRESS_FREE(ptr);
}

static const lzma_allocator g_lc_lzma_allocator = {lc_lzma_alloc, lc_lzma_free, NULL};

static int32_t lc_from_lzma(lzma_ret ret) {
    switch (ret) {
    case LZMA_DATA_ERROR:
    case LZMA_FORMAT_ERROR:
    case LZMA_OPTIONS_ERROR:
        return WASMOS_ERR_COMPRESS_DATA;
    case LZMA_MEMLIMIT_ERROR:
        return WASMOS_ERR_COMPRESS_TOO_LARGE;
    case LZMA_MEM_ERROR:
        return WASMOS_NOMEM;
    default:
        return WASMOS_ERR_COMPRESS_FAILED;
    }
}

/* Makes an LZMA1 encoder at `level` (xz's presets). The .lzma encoder writes
 * its 13-byte header ahead of any data; zip method 14 takes the properties
 * of it under a header of its own (APPNOTE 5.8.8: LZMA SDK version 2 bytes,
 * properties size 2 bytes little-endian) and drops the uncompressed size,
 * which the zip entry records instead. */
static int32_t lc_lzma_encoder(lc_stream_t* s) {
    lzma_options_lzma opt;
    if (lzma_lzma_preset(&opt, (uint32_t)s->level)) {
        return WASMOS_INVAL;
    }
    s->lz.allocator = &g_lc_lzma_allocator;
    lzma_ret ret = lzma_alone_encoder(&s->lz, &opt);
    if (ret != LZMA_OK) {
        return lc_from_lzma(ret);
    }
    s->lz_open = 1u;
    if (s->method != LC_METHOD_ZIP_LZMA) {
        return WASMOS_ERR_NONE;
    }
    uint8_t alone[LC_LZMA_ALONE_HEADER];
    s->lz.next_in = NULL;
    s->lz.avail_in = 0u;
    s->lz.next_out = alone;
    s->lz.avail_out = sizeof(alone);
    ret = lzma_code(&s->lz, LZMA_RUN);
    if ((ret != LZMA_OK && ret != LZMA_BUF_ERROR) || s->lz.avail_out != 0u) {
        return WASMOS_ERR_COMPRESS_FAILED;
    }
    s->hdr[0] = LZMA_VERSION_MAJOR;
    s->hdr[1] = LZMA_VERSION_MINOR;
    s->hdr[2] = LC_LZMA_PROPS;
    s->hdr[3] = 0u;
    memcpy(&s->hdr[4], alone, LC_LZMA_PROPS);
    s->hdr_len = LC_ZIP_LZMA_HEADER;
    s->hdr_pos = 0u;
    return WASMOS_ERR_NONE;
}

/* Makes a .lzma decoder within the stream's memory limit; liblzma refuses a
 * header whose dictionary needs more before allocating for it
 * (alone_decoder.c). */
static int32_t lc_lzma_decoder(lc_stream_t* s) {
    s->lz.allocator = &g_lc_lzma_allocator;
    lzma_ret ret = lzma_alone_decoder(&s->lz, s->limit);
    if (ret != LZMA_OK) {
        return lc_from_lzma(ret);
    }
    s->lz_open = 1u;
    return WASMOS_ERR_NONE;
}

/* One lzma_code call over the stream's next_in/avail_in and
 * next_out/avail_out, decoding; with `finish`, input that ends inside the
 * stream with room left in the output is TRUNCATED. */
static int32_t lc_lzma_decode_run(lc_stream_t* s, int finish) {
    for (;;) {
        size_t in_before = s->lz.avail_in;
        size_t out_before = s->lz.avail_out;
        lzma_ret ret = lzma_code(&s->lz, LZMA_RUN);
        if (ret == LZMA_STREAM_END) {
            return WASMOS_COMPRESS_END;
        }
        if (ret != LZMA_OK && ret != LZMA_BUF_ERROR) {
            return lc_from_lzma(ret);
        }
        if (finish && s->lz.avail_in == 0u && s->lz.avail_out != 0u) {
            /* lzma_code moves all it can per call: a call that moves nothing
             * shows the stream wants input there is none of. */
            if (s->lz.avail_in != in_before || s->lz.avail_out != out_before) {
                continue;
            }
            return WASMOS_ERR_COMPRESS_TRUNCATED;
        }
        return WASMOS_ERR_NONE;
    }
}

/* A .lzma or zip-method-14 decoding step. Zip method 14's header is gathered
 * first and turned into the .lzma header the decoder reads: the 5 properties
 * and the entry's size, or "unknown" (all ones), where the stream ends with
 * an end marker. */
static int32_t lc_lzma_decode(lc_stream_t* s, const uint8_t* src, uint32_t len, uint32_t* consumed,
                              uint8_t* dst, uint32_t cap, uint32_t* produced, int finish) {
    if (s->method == LC_METHOD_ZIP_LZMA && s->zip_hdr_len < LC_ZIP_LZMA_HEADER) {
        uint32_t take = LC_ZIP_LZMA_HEADER - s->zip_hdr_len;
        take = take < len ? take : len;
        if (take != 0u) {
            memcpy(&s->zip_hdr[s->zip_hdr_len], src, take);
        }
        s->zip_hdr_len = (uint8_t)(s->zip_hdr_len + take);
        *consumed += take;
        if (s->zip_hdr_len < LC_ZIP_LZMA_HEADER) {
            return finish ? WASMOS_ERR_COMPRESS_TRUNCATED : WASMOS_ERR_NONE;
        }
        if (s->zip_hdr[2] != LC_LZMA_PROPS || s->zip_hdr[3] != 0u) {
            return WASMOS_ERR_COMPRESS_DATA;
        }
        memcpy(s->hdr, &s->zip_hdr[4], LC_LZMA_PROPS);
        for (uint32_t i = 0; i < 8u; ++i) {
            s->hdr[LC_LZMA_PROPS + i] = (uint8_t)(s->known_size >> (8u * i));
        }
        s->hdr_len = LC_LZMA_ALONE_HEADER;
        s->hdr_pos = 0u;
    }
    s->lz.next_out = dst + *produced;
    s->lz.avail_out = cap - *produced;
    int32_t rc = WASMOS_ERR_NONE;
    if (s->hdr_pos < s->hdr_len) {
        /* The decoder reads a header whole without writing. */
        s->lz.next_in = &s->hdr[s->hdr_pos];
        s->lz.avail_in = s->hdr_len - s->hdr_pos;
        rc = lc_lzma_decode_run(s, 0);
        s->hdr_pos = (uint8_t)(s->hdr_len - s->lz.avail_in);
        if (rc != WASMOS_ERR_NONE || s->hdr_pos < s->hdr_len) {
            *produced = cap - (uint32_t)s->lz.avail_out;
            return rc;
        }
    }
    s->lz.next_in = src + *consumed;
    s->lz.avail_in = len - *consumed;
    rc = lc_lzma_decode_run(s, finish);
    *consumed = len - (uint32_t)s->lz.avail_in;
    *produced = cap - (uint32_t)s->lz.avail_out;
    return rc;
}

/* A .lzma or zip-method-14 encoding step, after lc_encode_step's checks
 * (the format has no flush; FINISH covers its step's input, as liblzma's
 * LZMA_FINISH sequence requires the same avail_in on every call of it). */
static int32_t lc_lzma_encode(lc_stream_t* s, const uint8_t* src, uint32_t len, uint32_t* consumed,
                              uint8_t* dst, uint32_t cap, uint32_t* produced) {
    uint32_t hdr_out = 0u;
    if (s->hdr_pos < s->hdr_len) {
        hdr_out = s->hdr_len - s->hdr_pos;
        hdr_out = hdr_out < cap ? hdr_out : cap;
        if (hdr_out != 0u) {
            memcpy(dst, &s->hdr[s->hdr_pos], hdr_out);
        }
        s->hdr_pos = (uint8_t)(s->hdr_pos + hdr_out);
        *produced = hdr_out;
        if (s->hdr_pos < s->hdr_len) {
            return WASMOS_ERR_NONE;
        }
    }
    s->lz.next_in = src;
    s->lz.avail_in = len;
    s->lz.next_out = dst + hdr_out;
    s->lz.avail_out = cap - hdr_out;
    int32_t rc = WASMOS_ERR_NONE;
    if (s->lz.avail_out != 0u && (s->finishing || s->lz.avail_in != 0u)) {
        lzma_ret ret = lzma_code(&s->lz, s->finishing ? LZMA_FINISH : LZMA_RUN);
        if (ret == LZMA_STREAM_END) {
            rc = WASMOS_COMPRESS_END;
        } else if (ret != LZMA_OK && ret != LZMA_BUF_ERROR) {
            rc = lc_from_lzma(ret);
        }
    }
    *consumed = len - (uint32_t)s->lz.avail_in;
    *produced = cap - (uint32_t)s->lz.avail_out;
    return rc;
}
#endif /* HAVE_LZMA */

/* ---- streams ------------------------------------------------------------- */

#ifdef HAVE_ZSTD
/* The window log of a memory limit: the largest power of two at or below it,
 * within what libzstd takes. */
static uint32_t lc_zstd_window_log(uint32_t limit) {
    uint32_t log = 31u - (uint32_t)__builtin_clz(limit);
    if (log < WASMOS_ZSTD_WINDOW_LOG_MIN) {
        return WASMOS_ZSTD_WINDOW_LOG_MIN;
    }
    return log > WASMOS_ZSTD_WINDOW_LOG_MAX ? WASMOS_ZSTD_WINDOW_LOG_MAX : log;
}

/* Makes a zstd decoder for the next frame, with the stream's window bound. */
static int32_t lc_zstd_decoder(lc_stream_t* s) {
    wasmos_zstd_stream_t* z = NULL;
    int32_t rc = wasmos_zstd_decompress_new(&z);
    if (rc == WASMOS_ERR_NONE) {
        rc = wasmos_zstd_set_window_max(z, lc_zstd_window_log(s->limit));
    }
    if (rc != WASMOS_ERR_NONE) {
        wasmos_zstd_free(z);
        return lc_from_codec(rc);
    }
    s->codec = z;
    return WASMOS_ERR_NONE;
}
#endif

#ifdef HAVE_BZIP2
/* The largest bzip2 block size (level) whose decoder fits a memory limit of
 * at least WASMOS_COMPRESS_LIMIT_MIN. */
static uint32_t lc_bz2_block_max(uint32_t limit) {
    uint32_t level = (limit - LC_BZ2_TABLES) / LC_BZ2_BYTES_PER_LEVEL;
    return level > LC_BZ2_LEVEL_MAX ? LC_BZ2_LEVEL_MAX : level;
}
#endif

/* Frees the codec below the stream. */
static void lc_codec_free(lc_stream_t* s) {
    if (!s->opened) {
        return;
    }
    switch (s->method) {
    case WASMOS_COMPRESS_DEFLATE:
    case WASMOS_COMPRESS_ZLIB:
    case WASMOS_COMPRESS_GZIP:
        wasmos_z_free(s->codec);
        break;
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        wasmos_zstd_free(s->codec);
        break;
#endif
#ifdef HAVE_BZIP2
    case WASMOS_COMPRESS_BZIP2:
        wasmos_bz2_free(s->codec);
        break;
#endif
#ifdef HAVE_LZMA
    case WASMOS_COMPRESS_XZ:
        wasmos_lzma_free(s->codec);
        break;
    case WASMOS_COMPRESS_LZMA:
    case LC_METHOD_ZIP_LZMA:
        if (s->lz_open) {
            lzma_end(&s->lz);
        }
        break;
#endif
    default:
        break;
    }
    s->codec = NULL;
    s->opened = 0u;
}

/* The libz format of a deflate-family method. */
static uint32_t lc_z_format(uint32_t method) {
    return method == WASMOS_COMPRESS_DEFLATE ? WASMOS_Z_DEFLATE
           : method == WASMOS_COMPRESS_ZLIB  ? WASMOS_Z_ZLIB
                                             : WASMOS_Z_GZIP;
}

/* Makes the codec below the stream for its decided method: an encoder at its
 * level, a decoder within its memory limit. */
static int32_t lc_codec_open(lc_stream_t* s) {
    int32_t rc = WASMOS_ERR_NONE;
    switch (s->method) {
    case WASMOS_COMPRESS_DEFLATE:
    case WASMOS_COMPRESS_ZLIB:
    case WASMOS_COMPRESS_GZIP: {
        wasmos_z_stream_t* z = NULL;
        rc = s->decode ? wasmos_z_inflate_new(lc_z_format(s->method), &z)
                       : wasmos_z_deflate_new(lc_z_format(s->method), s->level, &z);
        s->codec = z;
        break;
    }
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        if (s->decode) {
            rc = lc_zstd_decoder(s);
        } else {
            wasmos_zstd_stream_t* z = NULL;
            rc = wasmos_zstd_compress_new(s->level, &z);
            s->codec = z;
        }
        break;
#endif
#ifdef HAVE_BZIP2
    case WASMOS_COMPRESS_BZIP2: {
        wasmos_bz2_stream_t* z = NULL;
        if (s->decode) {
            rc = wasmos_bz2_decompress_new(0u, &z);
            if (rc == WASMOS_ERR_NONE) {
                rc = wasmos_bz2_set_block_max(z, lc_bz2_block_max(s->limit));
            }
        } else {
            rc = wasmos_bz2_compress_new(s->level, &z);
        }
        if (rc != WASMOS_ERR_NONE) {
            wasmos_bz2_free(z);
            z = NULL;
        }
        s->codec = z;
        break;
    }
#endif
#ifdef HAVE_LZMA
    case WASMOS_COMPRESS_XZ: {
        wasmos_lzma_stream_t* z = NULL;
        if (s->decode) {
            rc = wasmos_lzma_decompress_new(&z);
            if (rc == WASMOS_ERR_NONE) {
                rc = wasmos_lzma_set_memlimit(z, s->limit);
            }
        } else {
            rc = wasmos_lzma_compress_new((uint32_t)s->level, WASMOS_LZMA_CHECK_CRC64, &z);
        }
        if (rc != WASMOS_ERR_NONE) {
            wasmos_lzma_free(z);
            z = NULL;
        }
        s->codec = z;
        break;
    }
    case WASMOS_COMPRESS_LZMA:
    case LC_METHOD_ZIP_LZMA:
        rc = s->decode ? lc_lzma_decoder(s) : lc_lzma_encoder(s);
        if (rc != WASMOS_ERR_NONE && s->lz_open) {
            lzma_end(&s->lz);
            s->lz_open = 0u;
        }
        break;
#endif
    default:
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
    if (rc != WASMOS_ERR_NONE) {
        return lc_from_codec(rc);
    }
    s->opened = 1u;
    return WASMOS_ERR_NONE;
}

#ifdef HAVE_ZSTD
/* A zstd decoding step, across frames: after a frame's end a byte of input
 * begins the next, as libzstd's one-shot decompression reads frames, and a
 * FINISH step with none left ends the stream. */
static int32_t lc_zstd_decode(lc_stream_t* s, const uint8_t* src, uint32_t len, uint32_t* consumed,
                              uint8_t* dst, uint32_t cap, uint32_t* produced, uint32_t mode) {
    for (;;) {
        if (s->between) {
            if (*consumed == len) {
                return mode == WASMOS_COMPRESS_FINISH ? WASMOS_COMPRESS_END : WASMOS_ERR_NONE;
            }
            wasmos_zstd_free(s->codec);
            s->codec = NULL;
            int32_t rc = lc_zstd_decoder(s);
            if (rc != WASMOS_ERR_NONE) {
                s->opened = 0u;
                return rc;
            }
            s->between = 0u;
        }
        uint32_t c = 0u, p = 0u;
        int32_t rc = wasmos_zstd_step(s->codec,
                                      src + *consumed,
                                      len - *consumed,
                                      &c,
                                      dst + *produced,
                                      cap - *produced,
                                      &p,
                                      mode);
        *consumed += c;
        *produced += p;
        if (rc != WASMOS_ZSTD_END) {
            return lc_from_codec(rc);
        }
        s->between = 1u;
    }
}
#endif

/* One encoding call of the codec below, `mode` as the codec takes it. */
static int32_t lc_encode_codec(lc_stream_t* s, const uint8_t* in, uint32_t len, uint32_t* consumed,
                               uint8_t* out, uint32_t cap, uint32_t* produced, uint32_t mode) {
    switch (s->method) {
    case WASMOS_COMPRESS_DEFLATE:
    case WASMOS_COMPRESS_ZLIB:
    case WASMOS_COMPRESS_GZIP:
        return wasmos_z_step(s->codec, in, len, consumed, out, cap, produced, mode);
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        return wasmos_zstd_step(s->codec, in, len, consumed, out, cap, produced, mode);
#endif
#ifdef HAVE_BZIP2
    case WASMOS_COMPRESS_BZIP2:
        return wasmos_bz2_step(s->codec, in, len, consumed, out, cap, produced, mode);
#endif
#ifdef HAVE_LZMA
    case WASMOS_COMPRESS_XZ:
        return wasmos_lzma_step(s->codec, in, len, consumed, out, cap, produced, mode);
    case WASMOS_COMPRESS_LZMA:
    case LC_METHOD_ZIP_LZMA:
        return lc_lzma_encode(s, in, len, consumed, out, cap, produced);
#endif
    default:
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
}

/* One encoding step under libcompress.h's sequencing rules, which it checks
 * for every method before the codec sees the step, so that a step breaking
 * them answers WASMOS_INVAL, moves nothing and leaves the stream usable:
 * - after FINISH, every step passes FINISH and exactly the covered input
 *   not yet consumed;
 * - while a FLUSH is pending (its input not all consumed, or a step filled
 *   `dst`), every step hands at least its covered input not yet consumed.
 *   The codec then sees FLUSH over that covered input alone, whatever mode
 *   the step passes; the step's further input follows once the flush is
 *   written, in the step's own mode;
 * - FINISH over a pending flush covers the flush's input too.
 * .lzma has no flush. Sets *consumed and *produced. */
static int32_t lc_encode_step(lc_stream_t* s, const uint8_t* in, uint32_t len, uint32_t* consumed,
                              uint8_t* out, uint32_t cap, uint32_t* produced, uint32_t mode) {
    *consumed = 0u;
    *produced = 0u;
    if ((mode == WASMOS_COMPRESS_FLUSH &&
         (s->method == WASMOS_COMPRESS_LZMA || s->method == LC_METHOD_ZIP_LZMA)) ||
        (s->finishing && (mode != WASMOS_COMPRESS_FINISH || len != s->finish_left)) ||
        (s->flushing && len < s->covered)) {
        return WASMOS_INVAL;
    }
    if (mode == WASMOS_COMPRESS_FINISH && !s->finishing) {
        s->finishing = 1u;
        s->finish_left = len;
    }
    uint32_t c = 0u, p = 0u;
    int32_t rc = WASMOS_ERR_NONE;
    if (s->flushing && !s->finishing) {
        rc = lc_encode_codec(s, in, s->covered, &c, out, cap, &p, WASMOS_COMPRESS_FLUSH);
        s->covered -= c;
        if (rc != WASMOS_ERR_NONE || s->covered != 0u || p == cap) {
            *consumed = c;
            *produced = p;
            return rc;
        }
    }
    s->flushing = 0u;
    if (!s->finishing && mode == WASMOS_COMPRESS_FLUSH) {
        s->flushing = 1u;
        s->covered = len - c;
    }
    uint32_t c2 = 0u, p2 = 0u;
    rc = lc_encode_codec(s,
                         c != 0u ? in + c : in,
                         len - c,
                         &c2,
                         p != 0u ? out + p : out,
                         cap - p,
                         &p2,
                         s->finishing ? WASMOS_COMPRESS_FINISH : mode);
    if (s->flushing) {
        s->covered -= c2;
        if (rc == WASMOS_ERR_NONE && s->covered == 0u && p2 < cap - p) {
            s->flushing = 0u;
        }
    }
    *consumed = c + c2;
    *produced = p + p2;
    if (s->finishing) {
        s->finish_left -= *consumed;
    }
    return rc;
}

/* One step of the codec below a decided stream; *consumed and *produced
 * count on from what they hold. */
static int32_t lc_codec_step(lc_stream_t* s, const uint8_t* src, uint32_t len, uint32_t* consumed,
                             uint8_t* dst, uint32_t cap, uint32_t* produced, uint32_t mode) {
    if (!s->opened) {
        int32_t rc = lc_codec_open(s);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
    }
    const uint8_t* in = src + *consumed;
    uint32_t in_len = len - *consumed;
    uint8_t* out = dst + *produced;
    uint32_t out_cap = cap - *produced;
    uint32_t c = 0u, p = 0u;
    int32_t rc;
    if (!s->decode) {
        rc = lc_encode_step(s, in, in_len, &c, out, out_cap, &p, mode);
        *consumed += c;
        *produced += p;
        return lc_from_codec(rc);
    }
    switch (s->method) {
    case WASMOS_COMPRESS_DEFLATE:
    case WASMOS_COMPRESS_ZLIB:
    case WASMOS_COMPRESS_GZIP:
        rc = wasmos_z_step(s->codec, in, in_len, &c, out, out_cap, &p, mode);
        break;
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        return lc_zstd_decode(s, src, len, consumed, dst, cap, produced, mode);
#endif
#ifdef HAVE_BZIP2
    case WASMOS_COMPRESS_BZIP2:
        rc = wasmos_bz2_step(s->codec, in, in_len, &c, out, out_cap, &p, mode);
        break;
#endif
#ifdef HAVE_LZMA
    case WASMOS_COMPRESS_XZ:
        rc = wasmos_lzma_step(s->codec, in, in_len, &c, out, out_cap, &p, mode);
        break;
    case WASMOS_COMPRESS_LZMA:
    case LC_METHOD_ZIP_LZMA:
        rc = lc_lzma_decode(s, in, in_len, &c, out, out_cap, &p, mode == WASMOS_COMPRESS_FINISH);
        break;
#endif
    default:
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
    *consumed += c;
    *produced += p;
    return lc_from_codec(rc);
}

/* An AUTO stream's step while its magic is undecided: gathers up to
 * LC_MAGIC_MAX bytes, decides the method once the bytes do, then feeds the
 * gathered bytes to the decoder ahead of the rest of `src`. */
static int32_t lc_auto_step(lc_stream_t* s, const uint8_t* src, uint32_t len, uint32_t* consumed,
                            uint8_t* dst, uint32_t cap, uint32_t* produced, uint32_t mode) {
    if (s->deciding) {
        uint32_t take = LC_MAGIC_MAX - s->held_len;
        take = take < len ? take : len;
        if (take != 0u) {
            memcpy(&s->held[s->held_len], src, take);
        }
        s->held_len = (uint8_t)(s->held_len + take);
        *consumed += take;
        int32_t method = wasmos_compress_detect(s->held, s->held_len);
        if (method == WASMOS_ERR_COMPRESS_TRUNCATED) {
            return mode == WASMOS_COMPRESS_FINISH ? WASMOS_ERR_COMPRESS_TRUNCATED : WASMOS_ERR_NONE;
        }
        if (method < 0) {
            return method;
        }
        if (!lc_method_carried((uint32_t)method)) {
            return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
        }
        s->method = (uint32_t)method;
        s->deciding = 0u;
    }
    while (s->held_pos < s->held_len) {
        uint32_t c = 0u;
        uint32_t held_mode = mode == WASMOS_COMPRESS_FINISH && *consumed == len
                                 ? WASMOS_COMPRESS_FINISH
                                 : WASMOS_COMPRESS_RUN;
        int32_t rc = lc_codec_step(
            s, &s->held[s->held_pos], s->held_len - s->held_pos, &c, dst, cap, produced, held_mode);
        s->held_pos = (uint8_t)(s->held_pos + c);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
        if (c == 0u) {
            /* The output is full: the held bytes wait for the next step. */
            return WASMOS_ERR_NONE;
        }
    }
    return lc_codec_step(s, src, len, consumed, dst, cap, produced, mode);
}

/* The level an encoder of `method` takes for `level`, or a value the codec
 * refuses (WASMOS_INVAL from lc_stream_new). */
static int32_t lc_level(uint32_t method, int32_t level, int* ok) {
    *ok = 1;
    switch (method) {
    case WASMOS_COMPRESS_DEFLATE:
    case WASMOS_COMPRESS_ZLIB:
    case WASMOS_COMPRESS_GZIP:
        if (level == WASMOS_COMPRESS_LEVEL_DEFAULT) {
            return WASMOS_Z_LEVEL_DEFAULT;
        }
        *ok = level >= 0 && level <= LC_Z_LEVEL_MAX;
        return level;
#ifdef HAVE_ZSTD
    case WASMOS_COMPRESS_ZSTD:
        if (level == WASMOS_COMPRESS_LEVEL_DEFAULT) {
            return WASMOS_ZSTD_LEVEL_DEFAULT;
        }
        *ok = level >= WASMOS_ZSTD_LEVEL_MIN && level <= WASMOS_ZSTD_LEVEL_MAX;
        return level;
#endif
    case WASMOS_COMPRESS_BZIP2:
        if (level == WASMOS_COMPRESS_LEVEL_DEFAULT) {
            return LC_BZ2_LEVEL_DEFAULT;
        }
        *ok = level >= LC_BZ2_LEVEL_MIN && level <= LC_BZ2_LEVEL_MAX;
        return level;
    case WASMOS_COMPRESS_XZ:
    case WASMOS_COMPRESS_LZMA:
    case LC_METHOD_ZIP_LZMA:
        if (level == WASMOS_COMPRESS_LEVEL_DEFAULT) {
            return LC_XZ_PRESET_DEFAULT;
        }
        *ok = level >= 0 && level <= LC_XZ_PRESET_MAX;
        return level;
    default:
        *ok = 0;
        return level;
    }
}

int32_t lc_stream_new(uint32_t method, uint32_t direction, int32_t level, uint32_t limit,
                      lc_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (direction > WASMOS_COMPRESS_DECODE || method > LC_METHOD_ZIP_LZMA ||
        (method == WASMOS_COMPRESS_AUTO && direction == WASMOS_COMPRESS_ENCODE)) {
        return WASMOS_INVAL;
    }
    uint32_t base = method == LC_METHOD_ZIP_LZMA ? WASMOS_COMPRESS_LZMA : method;
    if (method != WASMOS_COMPRESS_AUTO && !lc_method_carried(base)) {
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
    int ok = 1;
    int32_t resolved = direction == WASMOS_COMPRESS_ENCODE ? lc_level(method, level, &ok) : 0;
    if (!ok) {
        return WASMOS_INVAL;
    }
    lc_stream_t* s = calloc(1u, sizeof(*s));
    if (s == NULL) {
        return WASMOS_NOMEM;
    }
    s->method = method;
    s->decode = direction == WASMOS_COMPRESS_DECODE;
    s->deciding = method == WASMOS_COMPRESS_AUTO;
    s->level = resolved;
    s->limit = limit;
#ifdef HAVE_LZMA
    s->known_size = UINT64_MAX;
#endif
    if (!s->decode) {
        /* An encoder is made at once, so a level its codec refuses is
         * refused here. */
        int32_t rc = lc_codec_open(s);
        if (rc != WASMOS_ERR_NONE) {
            free(s);
            return rc;
        }
    }
    *out = s;
    return WASMOS_ERR_NONE;
}

void lc_stream_set_known_size(lc_stream_t* stream, uint64_t size) {
#ifdef HAVE_LZMA
    stream->known_size = size;
#else
    (void)stream;
    (void)size;
#endif
}

int32_t wasmos_compress_new(uint32_t method, uint32_t direction, int32_t level,
                            wasmos_compress_stream_t** out) {
    if (method == LC_METHOD_ZIP_LZMA) {
        if (out != NULL) {
            *out = NULL;
        }
        return WASMOS_INVAL;
    }
    return lc_stream_new(method, direction, level, WASMOS_COMPRESS_LIMIT_DEFAULT, out);
}

int32_t wasmos_compress_set_limit(wasmos_compress_stream_t* stream, uint32_t limit) {
    if (stream == NULL || !stream->decode || stream->stepped || limit < WASMOS_COMPRESS_LIMIT_MIN) {
        return WASMOS_INVAL;
    }
    stream->limit = limit;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_method(const wasmos_compress_stream_t* stream, uint32_t* out) {
    if (stream == NULL || out == NULL) {
        return WASMOS_INVAL;
    }
    *out = stream->deciding ? WASMOS_COMPRESS_AUTO : stream->method;
    return WASMOS_ERR_NONE;
}

void wasmos_compress_free(wasmos_compress_stream_t* stream) {
    if (stream == NULL) {
        return;
    }
    lc_codec_free(stream);
    free(stream);
}

int32_t wasmos_compress_step(wasmos_compress_stream_t* stream, const uint8_t* src, uint32_t len,
                             uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                             uint32_t mode) {
    if (consumed != NULL) {
        *consumed = 0u;
    }
    if (produced != NULL) {
        *produced = 0u;
    }
    if (stream == NULL || consumed == NULL || produced == NULL || !lc_buffer_ok(src, len) ||
        !lc_buffer_ok(dst, cap) || mode > WASMOS_COMPRESS_FINISH) {
        return WASMOS_INVAL;
    }
    if (stream->sticky != 0) {
        return stream->sticky;
    }
    int32_t rc = stream->method == WASMOS_COMPRESS_AUTO || stream->held_pos < stream->held_len
                     ? lc_auto_step(stream, src, len, consumed, dst, cap, produced, mode)
                     : lc_codec_step(stream, src, len, consumed, dst, cap, produced, mode);
    if (rc == WASMOS_INVAL && *consumed == 0u && *produced == 0u) {
        /* A step that broke the sequencing rules moved nothing and leaves
         * the stream as it was. */
        return rc;
    }
    stream->stepped = 1u;
    if (rc != WASMOS_ERR_NONE) {
        stream->sticky = rc;
    }
    return rc;
}

/* ---- one-shot ------------------------------------------------------------ */

int32_t wasmos_compress_compress(uint32_t method, int32_t level, const uint8_t* src, uint32_t len,
                                 uint8_t* dst, uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!lc_buffer_ok(src, len) || !lc_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    lc_stream_t* s = NULL;
    int32_t rc = wasmos_compress_new(method, WASMOS_COMPRESS_ENCODE, level, &s);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    uint32_t in = 0u, out = 0u;
    for (;;) {
        uint32_t c = 0u, p = 0u;
        rc = wasmos_compress_step(
            s, src + in, len - in, &c, dst + out, cap - out, &p, WASMOS_COMPRESS_FINISH);
        in += c;
        out += p;
        if (rc == WASMOS_COMPRESS_END) {
            rc = WASMOS_ERR_NONE;
            break;
        }
        if (rc != WASMOS_ERR_NONE) {
            break;
        }
        if (c == 0u && p == 0u) {
            rc = out == cap ? WASMOS_ERR_COMPRESS_NO_SPACE : WASMOS_ERR_COMPRESS_FAILED;
            break;
        }
    }
    wasmos_compress_free(s);
    if (rc == WASMOS_ERR_NONE) {
        *out_len = out;
    }
    return rc;
}

int32_t wasmos_compress_decompress(uint32_t method, const uint8_t* src, uint32_t len, uint8_t* dst,
                                   uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!lc_buffer_ok(src, len) || !lc_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    lc_stream_t* s = NULL;
    int32_t rc = wasmos_compress_new(method, WASMOS_COMPRESS_DECODE, 0, &s);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    /* Once `dst` is full, the decoder writes to `spare`: a byte there means
     * the result does not fit. */
    uint8_t spare = 0u;
    int probing = 0;
    uint32_t in = 0u, out = 0u;
    for (;;) {
        if (!probing && out == cap) {
            probing = 1;
        }
        uint32_t c = 0u, p = 0u;
        rc = wasmos_compress_step(s,
                                  src + in,
                                  len - in,
                                  &c,
                                  probing ? &spare : dst + out,
                                  probing ? 1u : cap - out,
                                  &p,
                                  WASMOS_COMPRESS_FINISH);
        in += c;
        if (probing && p != 0u) {
            rc = WASMOS_ERR_COMPRESS_NO_SPACE;
            break;
        }
        out += p;
        if (rc == WASMOS_COMPRESS_END) {
            rc = in == len ? WASMOS_ERR_NONE : WASMOS_ERR_COMPRESS_TRAILING;
            break;
        }
        if (rc != WASMOS_ERR_NONE) {
            break;
        }
        if (c == 0u && p == 0u) {
            /* A step that moved nothing would be repeated forever. */
            rc = WASMOS_ERR_COMPRESS_FAILED;
            break;
        }
    }
    wasmos_compress_free(s);
    if (rc == WASMOS_ERR_NONE) {
        *out_len = out;
    }
    return rc;
}
