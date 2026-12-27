/* libbz2.c - wasmos/libbz2.h over libbzip2 (libs/bzip2, vendored unmodified,
 * built with BZ_NO_STDIO). Every libbzip2 return code is mapped to a packed
 * code here; none crosses the library boundary.
 *
 * libbzip2's decoder ends at a stream's end and has no reset: the next
 * stream of a sequence gets a fresh decoder (BZ2_bzDecompressEnd, then
 * BZ2_bzDecompressInit). The decoder reads its input one byte at a time as it
 * needs bits, so the bytes it consumed since its init are exactly the
 * stream's, and the fourth -- the block size digit of "BZh1".."BZh9", which
 * makes it allocate (decompress.c, BZ_X_MAGIC_4) -- is checked here against
 * the stream's block size bound before the decoder sees it. */

#include "bzlib.h"

/* libbz2.wlp compiles with hidden visibility (src/libbz2/BUILD.py); the API
 * of wasmos/libbz2.h is exported, as bzlib.h's is (by name). */
#pragma GCC visibility push(default)
#include "wasmos/libbz2.h"
#pragma GCC visibility pop

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"

/* The allocator of every libbzip2 stream the library makes, and so of all of
 * libbzip2's memory (bz_stream.bzalloc / bzfree): libc's malloc and free,
 * unless LIBBZ2_MALLOC and LIBBZ2_FREE name others --
 * tests/unit/test_libbz2.c compiles this file with a pair that records
 * allocation sizes. */
#ifdef LIBBZ2_MALLOC
void* LIBBZ2_MALLOC(size_t size);
void LIBBZ2_FREE(void* ptr);
#else
#define LIBBZ2_MALLOC malloc
#define LIBBZ2_FREE free
#endif

/* The first byte of every bzip2 stream ("BZh", then the block size digit). */
#define LIBBZ2_MAGIC_B 0x42u
/* The offset of the block size digit in a stream. */
#define LIBBZ2_LEVEL_OFFSET 3u

/* libbzip2's BZ_NO_STDIO handler of an internal assertion failure
 * (bzlib_private.h, AssertH), a defect in libbzip2 or corrupted memory; its
 * streams are invalid from then on (bzip2 manual 3.8), so the process ends
 * as it would with libbzip2's stdio handler, with abort's status (134). It
 * calls exit, not abort: the library would import env.abort, a host-call
 * name (AssemblyScript's abort, abi/hostcalls.yaml), and a link-set member
 * that imports one runs compiled at load instead of from its AOT binary
 * (src/kernel/warp_driver.cpp). */
void bz_internal_error(int errcode) {
    fprintf(stderr, "libbz2: libbzip2 internal error %d\n", errcode);
    exit(134);
}

static void* libbz2_alloc(void* opaque, int items, int size) {
    (void)opaque;
    return LIBBZ2_MALLOC((size_t)items * (size_t)size);
}

static void libbz2_dealloc(void* opaque, void* ptr) {
    (void)opaque;
    LIBBZ2_FREE(ptr);
}

/* What a decoder of one or more streams needs between calls; one-shot
 * decompression keeps it on the stack. */
typedef struct {
    bz_stream bz;
    uint8_t small;     /* BZ2_bzDecompressInit's `small` */
    uint8_t block_max; /* the largest block size digit accepted, 1..9 */
    uint8_t between;   /* 1 after a stream's end, before what follows */
} libbz2_decoder_t;

struct wasmos_bz2_stream {
    bz_stream bz;             /* a compressing stream's state */
    libbz2_decoder_t decoder; /* a decompressing stream's state */
    uint8_t compressing;      /* 1 for a compressing stream */
    uint8_t flushing;         /* 1 while libbzip2 is in its FLUSHING mode */
    uint8_t finishing;        /* 1 once a compressing step passed WASMOS_BZ2_FINISH */
    uint8_t bz_finishing;     /* 1 once libbzip2 is in its FINISHING mode */
    uint8_t stepped;          /* 1 once a step reached libbzip2 */
    uint32_t covered;         /* the input libbzip2's flush or finish still covers */
    uint32_t finish_left;     /* the input the FINISH still covers, once `finishing` */
    int32_t sticky;           /* WASMOS_BZ2_END or the failure a step answered, else 0 */
};

static int libbz2_level_ok(int32_t level) {
    return level >= WASMOS_BZ2_LEVEL_MIN && level <= WASMOS_BZ2_LEVEL_MAX;
}

/* A NULL buffer is a valid empty one only. */
static int libbz2_buffer_ok(const void* buf, uint32_t len) {
    return buf != NULL || len == 0u;
}

/* libbzip2 reads from next_in through a non-const pointer it never writes
 * through (bzlib.h, bz_stream). */
static char* libbz2_input(const uint8_t* src) {
    return (char*)(uintptr_t)src;
}

/* The output pointer for `dst`: an empty output points at a byte nothing
 * writes. */
static uint8_t g_libbz2_no_output;

static char* libbz2_output(uint8_t* dst) {
    return (char*)(dst != NULL ? dst : &g_libbz2_no_output);
}

/* The packed code of a failed decompression. */
static int32_t libbz2_decode_error(int ret) {
    switch (ret) {
    case BZ_DATA_ERROR:
    case BZ_DATA_ERROR_MAGIC:
        return WASMOS_ERR_BZIP2_DATA;
    case BZ_MEM_ERROR:
        return WASMOS_NOMEM;
    default:
        return WASMOS_ERR_BZIP2_FAILED;
    }
}

static void libbz2_set_allocator(bz_stream* bz) {
    bz->bzalloc = libbz2_alloc;
    bz->bzfree = libbz2_dealloc;
    bz->opaque = NULL;
}

/* Starts a decoder on the next stream; next_in, avail_in, next_out and
 * avail_out are kept. */
static int32_t libbz2_decoder_init(libbz2_decoder_t* d) {
    int ret = BZ2_bzDecompressInit(&d->bz, 0, d->small);
    if (ret != BZ_OK) {
        d->bz.state = NULL;
        return ret == BZ_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_BZIP2_FAILED;
    }
    d->between = 0u;
    return WASMOS_ERR_NONE;
}

static void libbz2_decoder_end(libbz2_decoder_t* d) {
    if (d->bz.state != NULL) {
        BZ2_bzDecompressEnd(&d->bz);
        d->bz.state = NULL;
    }
}

/* Refuses a stream whose block size digit, about to be read, exceeds the
 * decoder's bound. Only the digit of a "BZh" signature is judged: the
 * decoder checked the signature bytes it already consumed (it refuses a
 * wrong one as it reads it), the unread ones are checked here, and input
 * that is no bzip2 signature, or a digit outside '1'..'9', is libbzip2's to
 * refuse (BZ_DATA_ERROR_MAGIC). */
static int32_t libbz2_check_header(const libbz2_decoder_t* d) {
    static const uint8_t k_signature[LIBBZ2_LEVEL_OFFSET] = {'B', 'Z', 'h'};
    uint32_t seen = d->bz.total_in_lo32;
    if (d->bz.total_in_hi32 != 0u || seen > LIBBZ2_LEVEL_OFFSET ||
        d->bz.avail_in <= LIBBZ2_LEVEL_OFFSET - seen) {
        return WASMOS_ERR_NONE;
    }
    for (uint32_t i = seen; i < LIBBZ2_LEVEL_OFFSET; ++i) {
        if ((uint8_t)d->bz.next_in[i - seen] != k_signature[i]) {
            return WASMOS_ERR_NONE;
        }
    }
    uint8_t digit = (uint8_t)d->bz.next_in[LIBBZ2_LEVEL_OFFSET - seen];
    if (digit > (uint8_t)('0' + d->block_max) && digit <= (uint8_t)'9') {
        return WASMOS_ERR_BZIP2_TOO_LARGE;
    }
    return WASMOS_ERR_NONE;
}

/* Whether the unread input after a stream's end begins another: its first
 * byte is 'B'. The decoder then answers a byte that is no bzip2 header with
 * BZ_DATA_ERROR_MAGIC. */
static int libbz2_next_stream(const libbz2_decoder_t* d) {
    return d->bz.avail_in != 0u && (uint8_t)d->bz.next_in[0] == LIBBZ2_MAGIC_B;
}

/* One decoder call after the header check; BZ_OK, BZ_STREAM_END, or a
 * failure as its packed code in *rc. */
static int libbz2_decode(libbz2_decoder_t* d, int32_t* rc) {
    *rc = libbz2_check_header(d);
    if (*rc != WASMOS_ERR_NONE) {
        return BZ_DATA_ERROR;
    }
    int ret = BZ2_bzDecompress(&d->bz);
    if (ret != BZ_OK && ret != BZ_STREAM_END) {
        *rc = libbz2_decode_error(ret);
    }
    return ret;
}

uint32_t wasmos_bz2_bound(uint32_t len) {
    uint64_t bound = (uint64_t)len + ((uint64_t)len + 99u) / 100u + 600u;
    return bound > UINT32_MAX ? 0u : (uint32_t)bound;
}

int32_t wasmos_bz2_compress(int32_t level, const uint8_t* src, uint32_t len, uint8_t* dst,
                            uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!libbz2_level_ok(level) || !libbz2_buffer_ok(src, len) || !libbz2_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    bz_stream bz;
    memset(&bz, 0, sizeof(bz));
    libbz2_set_allocator(&bz);
    int ret = BZ2_bzCompressInit(&bz, level, 0, 0);
    if (ret != BZ_OK) {
        return ret == BZ_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_BZIP2_FAILED;
    }
    bz.next_in = libbz2_input(src);
    bz.avail_in = len;
    bz.next_out = libbz2_output(dst);
    bz.avail_out = cap;
    int32_t rc;
    for (;;) {
        if (bz.avail_out == 0u) {
            /* BZ_FINISH answers BZ_SEQUENCE_ERROR when it cannot move. */
            rc = WASMOS_ERR_BZIP2_NO_SPACE;
            break;
        }
        ret = BZ2_bzCompress(&bz, BZ_FINISH);
        if (ret == BZ_STREAM_END) {
            rc = WASMOS_ERR_NONE;
            break;
        }
        if (ret != BZ_FINISH_OK) {
            rc = ret == BZ_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_BZIP2_FAILED;
            break;
        }
    }
    if (rc == WASMOS_ERR_NONE) {
        *out_len = cap - bz.avail_out;
    }
    BZ2_bzCompressEnd(&bz);
    return rc;
}

int32_t wasmos_bz2_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                              uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!libbz2_buffer_ok(src, len) || !libbz2_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    libbz2_decoder_t d;
    memset(&d, 0, sizeof(d));
    libbz2_set_allocator(&d.bz);
    d.block_max = WASMOS_BZ2_LEVEL_MAX;
    int32_t rc = libbz2_decoder_init(&d);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    d.bz.next_in = libbz2_input(src);
    d.bz.avail_in = len;
    d.bz.next_out = libbz2_output(dst);
    d.bz.avail_out = cap;
    /* Once `dst` is full, the decoder writes to `spare`: a byte there means
     * the result does not fit. */
    char spare = 0;
    int probing = 0;
    for (;;) {
        if (!probing && d.bz.avail_out == 0u) {
            probing = 1;
            d.bz.next_out = &spare;
            d.bz.avail_out = 1u;
        }
        int ret = libbz2_decode(&d, &rc);
        if (probing && d.bz.avail_out == 0u) {
            rc = WASMOS_ERR_BZIP2_NO_SPACE;
            break;
        }
        if (ret == BZ_STREAM_END) {
            if (d.bz.avail_in == 0u) {
                rc = WASMOS_ERR_NONE;
                break;
            }
            if (!libbz2_next_stream(&d)) {
                rc = WASMOS_ERR_BZIP2_TRAILING;
                break;
            }
            libbz2_decoder_end(&d);
            rc = libbz2_decoder_init(&d);
            if (rc != WASMOS_ERR_NONE) {
                break;
            }
            continue;
        }
        if (ret != BZ_OK) {
            break;
        }
        if (d.bz.avail_out != 0u) {
            /* BZ_OK with room left: the decoder stopped for want of input
             * (decompress.c answers BZ_OK only for an empty input or a full
             * output). */
            rc = d.bz.avail_in == 0u ? WASMOS_ERR_BZIP2_TRUNCATED : WASMOS_ERR_BZIP2_FAILED;
            break;
        }
    }
    if (rc == WASMOS_ERR_NONE) {
        *out_len = probing ? cap : cap - d.bz.avail_out;
    }
    libbz2_decoder_end(&d);
    return rc;
}

int32_t wasmos_bz2_compress_new(int32_t level, wasmos_bz2_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (!libbz2_level_ok(level)) {
        return WASMOS_INVAL;
    }
    wasmos_bz2_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    libbz2_set_allocator(&stream->bz);
    int ret = BZ2_bzCompressInit(&stream->bz, level, 0, 0);
    if (ret != BZ_OK) {
        free(stream);
        return ret == BZ_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_BZIP2_FAILED;
    }
    stream->compressing = 1u;
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_bz2_decompress_new(uint32_t flags, wasmos_bz2_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if ((flags & ~WASMOS_BZ2_SMALL) != 0u) {
        return WASMOS_INVAL;
    }
    wasmos_bz2_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    libbz2_set_allocator(&stream->decoder.bz);
    stream->decoder.small = (flags & WASMOS_BZ2_SMALL) != 0u ? 1u : 0u;
    stream->decoder.block_max = WASMOS_BZ2_LEVEL_MAX;
    int32_t rc = libbz2_decoder_init(&stream->decoder);
    if (rc != WASMOS_ERR_NONE) {
        free(stream);
        return rc;
    }
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_bz2_set_block_max(wasmos_bz2_stream_t* stream, uint32_t level) {
    if (stream == NULL || stream->compressing || stream->stepped ||
        level < (uint32_t)WASMOS_BZ2_LEVEL_MIN || level > (uint32_t)WASMOS_BZ2_LEVEL_MAX) {
        return WASMOS_INVAL;
    }
    stream->decoder.block_max = (uint8_t)level;
    return WASMOS_ERR_NONE;
}

void wasmos_bz2_free(wasmos_bz2_stream_t* stream) {
    if (stream == NULL) {
        return;
    }
    if (stream->compressing) {
        BZ2_bzCompressEnd(&stream->bz);
    } else {
        libbz2_decoder_end(&stream->decoder);
    }
    free(stream);
}

/* One libbzip2 call in its FLUSHING or FINISHING mode, which requires
 * avail_in to be the input the flush covers (bzlib.c, BZ2_bzCompress: the
 * avail_in_expect check); bytes beyond it stay with the caller for now.
 * Returns libbzip2's answer. */
static int libbz2_compress_covered(wasmos_bz2_stream_t* s, int action) {
    uint32_t beyond = s->bz.avail_in - s->covered;
    s->bz.avail_in = s->covered;
    int ret = BZ2_bzCompress(&s->bz, action);
    s->covered = s->bz.avail_in;
    s->bz.avail_in += beyond;
    return ret;
}

/* One compressing step; `mode` is valid. A step that passes
 * WASMOS_BZ2_FINISH locks the stream into finishing at once, covering the
 * step's input (finish_left), whether or not a flush is still pending or the
 * output has room; libbzip2 enters its FINISHING mode once the flush is
 * written. */
static int32_t libbz2_compress_step(wasmos_bz2_stream_t* s, uint32_t mode) {
    if (s->finishing && (mode != WASMOS_BZ2_FINISH || s->bz.avail_in != s->finish_left)) {
        return WASMOS_INVAL;
    }
    if (s->flushing && s->bz.avail_in < s->covered) {
        return WASMOS_INVAL;
    }
    if (mode == WASMOS_BZ2_FINISH && !s->finishing) {
        s->finishing = 1u;
        s->finish_left = s->bz.avail_in;
    }
    int flushed = 0;
    for (;;) {
        if (!s->bz_finishing && !s->flushing) {
            if (s->finishing) {
                s->bz_finishing = 1u;
                s->covered = s->bz.avail_in;
            } else if (mode == WASMOS_BZ2_FLUSH && !(flushed && s->bz.avail_in == 0u)) {
                s->flushing = 1u;
                s->covered = s->bz.avail_in;
            } else {
                if (s->bz.avail_in == 0u || s->bz.avail_out == 0u) {
                    return WASMOS_ERR_NONE;
                }
                /* BZ_RUN answers BZ_PARAM_ERROR when nothing could move,
                 * which the check above rules out. */
                int ret = BZ2_bzCompress(&s->bz, BZ_RUN);
                return ret == BZ_RUN_OK ? WASMOS_ERR_NONE : (s->sticky = WASMOS_ERR_BZIP2_FAILED);
            }
        }
        if (s->bz.avail_out == 0u) {
            /* Nothing moves without output room; libbzip2 answers a
             * finishing call that cannot move with BZ_SEQUENCE_ERROR. */
            return WASMOS_ERR_NONE;
        }
        if (s->bz_finishing) {
            int ret = libbz2_compress_covered(s, BZ_FINISH);
            if (ret == BZ_STREAM_END) {
                return s->sticky = WASMOS_BZ2_END;
            }
            return ret == BZ_FINISH_OK ? WASMOS_ERR_NONE : (s->sticky = WASMOS_ERR_BZIP2_FAILED);
        }
        int ret = libbz2_compress_covered(s, BZ_FLUSH);
        if (ret == BZ_FLUSH_OK) {
            /* The output filled before the flush was written. */
            return WASMOS_ERR_NONE;
        }
        if (ret != BZ_RUN_OK) {
            return s->sticky = WASMOS_ERR_BZIP2_FAILED;
        }
        s->flushing = 0u;
        flushed = 1;
    }
}

/* One decompressing step. */
static int32_t libbz2_decompress_step(wasmos_bz2_stream_t* s, uint32_t mode) {
    libbz2_decoder_t* d = &s->decoder;
    for (;;) {
        if (d->between) {
            if (libbz2_next_stream(d)) {
                libbz2_decoder_end(d);
                int32_t rc = libbz2_decoder_init(d);
                if (rc != WASMOS_ERR_NONE) {
                    return s->sticky = rc;
                }
            } else if (d->bz.avail_in == 0u && mode != WASMOS_BZ2_FINISH) {
                /* Nothing after the stream yet: more input decides. */
                return WASMOS_ERR_NONE;
            } else {
                /* A byte that starts no stream ends the input, unconsumed. */
                return s->sticky = WASMOS_BZ2_END;
            }
        }
        if (d->bz.avail_in == 0u && d->bz.avail_out == 0u) {
            return WASMOS_ERR_NONE;
        }
        int32_t rc;
        int ret = libbz2_decode(d, &rc);
        if (ret == BZ_STREAM_END) {
            d->between = 1u;
            continue;
        }
        if (ret != BZ_OK) {
            return s->sticky = rc;
        }
        if (mode == WASMOS_BZ2_FINISH && d->bz.avail_in == 0u && d->bz.avail_out != 0u) {
            return s->sticky = WASMOS_ERR_BZIP2_TRUNCATED;
        }
        return WASMOS_ERR_NONE;
    }
}

int32_t wasmos_bz2_step(wasmos_bz2_stream_t* stream, const uint8_t* src, uint32_t len,
                        uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                        uint32_t mode) {
    if (consumed != NULL) {
        *consumed = 0u;
    }
    if (produced != NULL) {
        *produced = 0u;
    }
    if (stream == NULL || consumed == NULL || produced == NULL || !libbz2_buffer_ok(src, len) ||
        !libbz2_buffer_ok(dst, cap) || mode > WASMOS_BZ2_FINISH) {
        return WASMOS_INVAL;
    }
    if (stream->sticky != 0) {
        return stream->sticky;
    }
    stream->stepped = 1u;
    bz_stream* bz = stream->compressing ? &stream->bz : &stream->decoder.bz;
    bz->next_in = libbz2_input(src);
    bz->avail_in = len;
    bz->next_out = libbz2_output(dst);
    bz->avail_out = cap;
    int32_t rc = stream->compressing ? libbz2_compress_step(stream, mode)
                                     : libbz2_decompress_step(stream, mode);
    *consumed = len - bz->avail_in;
    *produced = cap - bz->avail_out;
    if (stream->compressing && stream->finishing && rc != WASMOS_INVAL) {
        stream->finish_left -= *consumed;
    }
    /* The buffers are the caller's for this step only. */
    bz->next_in = NULL;
    bz->avail_in = 0u;
    bz->next_out = NULL;
    bz->avail_out = 0u;
    return rc;
}
