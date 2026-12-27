/* liblzma.c - wasmos/liblzma.h over liblzma (libs/xz, vendored unmodified;
 * configuration in scripts/buildgen/xz_sources.py). Every lzma_ret is mapped
 * to a packed code here; none crosses the library boundary.
 *
 * A decoder decodes one .xz stream (lzma_stream_decoder without
 * LZMA_CONCATENATED) and is started again on the next; what lies between --
 * stream padding, the next stream's magic, other bytes -- is read here (xz
 * file format 2.2), so that bytes after the last stream are told apart from
 * a corrupt stream. liblzma checks a block's memory need against the
 * decoder's limit before it allocates for the block (stream_decoder.c,
 * SEQ_BLOCK_INIT). */

#include "lzma.h"

/* liblzma.wlp compiles with hidden visibility (src/liblzma/BUILD.py); the API
 * of wasmos/liblzma.h is exported, as lzma.h's is (HAVE_VISIBILITY). */
#pragma GCC visibility push(default)
#include "wasmos/liblzma.h"
#pragma GCC visibility pop

#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"

/* The allocator of every liblzma coder the library makes, and so of all of
 * liblzma's memory (lzma_stream.allocator): libc's malloc and free, unless
 * LIBLZMA_MALLOC and LIBLZMA_FREE name others -- tests/unit/test_liblzma.c
 * compiles this file with a pair that records allocation sizes. */
#ifdef LIBLZMA_MALLOC
void* LIBLZMA_MALLOC(size_t size);
void LIBLZMA_FREE(void* ptr);
#else
#define LIBLZMA_MALLOC malloc
#define LIBLZMA_FREE free
#endif

/* The first byte of every .xz stream's magic (FD 37 7A 58 5A 00, xz file
 * format 2.1.1.1). */
#define LIBLZMA_MAGIC_0 0xFDu

/* liblzma_between's answer when a new stream begins. */
#define LIBLZMA_NEXT_STREAM 2

/* lzma_allocator.alloc: liblzma takes NULL for a failure, which malloc(0)
 * may answer, so an empty request gets one byte. */
static void* liblzma_alloc(void* opaque, size_t nmemb, size_t size) {
    (void)opaque;
    if (size != 0u && nmemb > SIZE_MAX / size) {
        return NULL;
    }
    size_t bytes = nmemb * size;
    return LIBLZMA_MALLOC(bytes != 0u ? bytes : 1u);
}

static void liblzma_dealloc(void* opaque, void* ptr) {
    (void)opaque;
    LIBLZMA_FREE(ptr);
}

static const lzma_allocator g_liblzma_allocator = {liblzma_alloc, liblzma_dealloc, NULL};

/* A decoder of one or more streams; one-shot decompression keeps it on the
 * stack. */
typedef struct {
    lzma_stream lz;
    uint32_t memlimit; /* each stream's memory limit, in bytes */
    uint8_t between;   /* 1 after a stream's end, before what follows */
    uint8_t padding;   /* the stream padding read since then, modulo 4 */
} liblzma_decoder_t;

struct wasmos_lzma_stream {
    lzma_stream lz;            /* a compressing stream's state */
    liblzma_decoder_t decoder; /* a decompressing stream's state */
    uint8_t compressing;       /* 1 for a compressing stream */
    uint8_t flushing;          /* 1 while liblzma is in its LZMA_SYNC_FLUSH sequence */
    uint8_t finishing;         /* 1 once a compressing step passed WASMOS_LZMA_FINISH */
    uint8_t lz_finishing;      /* 1 once liblzma is in its LZMA_FINISH sequence */
    uint8_t stepped;           /* 1 once a step reached liblzma */
    uint32_t covered;          /* the input liblzma's flush or finish still covers */
    uint32_t finish_left;      /* the input the FINISH still covers, once `finishing` */
    int32_t sticky;            /* WASMOS_LZMA_END or the failure a step answered, else 0 */
};

static int liblzma_preset_ok(uint32_t preset) {
    return (preset & ~WASMOS_LZMA_EXTREME) <= WASMOS_LZMA_PRESET_MAX;
}

static int liblzma_check_ok(uint32_t check) {
    return check == WASMOS_LZMA_CHECK_NONE || check == WASMOS_LZMA_CHECK_CRC32 ||
           check == WASMOS_LZMA_CHECK_CRC64 || check == WASMOS_LZMA_CHECK_SHA256;
}

/* A NULL buffer is a valid empty one only. */
static int liblzma_buffer_ok(const void* buf, uint32_t len) {
    return buf != NULL || len == 0u;
}

/* The packed code of a failed lzma_ret. */
static int32_t liblzma_error(lzma_ret ret) {
    switch (ret) {
    case LZMA_DATA_ERROR:
    case LZMA_FORMAT_ERROR:
        return WASMOS_ERR_LZMA_DATA;
    case LZMA_MEMLIMIT_ERROR:
        return WASMOS_ERR_LZMA_TOO_LARGE;
    case LZMA_OPTIONS_ERROR:
    case LZMA_UNSUPPORTED_CHECK:
        return WASMOS_ERR_LZMA_OPTIONS;
    case LZMA_MEM_ERROR:
        return WASMOS_NOMEM;
    default:
        return WASMOS_ERR_LZMA_FAILED;
    }
}

static void liblzma_stream_init(lzma_stream* lz) {
    memset(lz, 0, sizeof(*lz));
    lz->allocator = &g_liblzma_allocator;
}

/* Starts the decoder on the next stream; next_in, avail_in, next_out and
 * avail_out are kept. A check type liblzma does not build is refused
 * (LZMA_TELL_UNSUPPORTED_CHECK), not decoded unverified. */
static int32_t liblzma_decoder_init(liblzma_decoder_t* d) {
    lzma_ret ret = lzma_stream_decoder(&d->lz, d->memlimit, LZMA_TELL_UNSUPPORTED_CHECK);
    if (ret != LZMA_OK) {
        return liblzma_error(ret);
    }
    d->between = 0u;
    d->padding = 0u;
    return WASMOS_ERR_NONE;
}

/* Reads what follows a stream's end: stream padding, then the byte that
 * decides. Returns LIBLZMA_NEXT_STREAM when a new stream begins (the decoder
 * started on it), 0 when more input must decide, WASMOS_LZMA_END when the
 * input ended, or a failure. */
static int32_t liblzma_between(liblzma_decoder_t* d, int finish) {
    while (d->lz.avail_in != 0u && d->lz.next_in[0] == 0u) {
        d->lz.next_in++;
        d->lz.avail_in--;
        d->padding = (uint8_t)((d->padding + 1u) & 3u);
    }
    if (d->lz.avail_in == 0u && !finish) {
        return 0;
    }
    if (d->padding != 0u) {
        return WASMOS_ERR_LZMA_DATA;
    }
    if (d->lz.avail_in == 0u || d->lz.next_in[0] != LIBLZMA_MAGIC_0) {
        /* A byte that starts no stream ends the input, unconsumed. */
        return WASMOS_LZMA_END;
    }
    int32_t rc = liblzma_decoder_init(d);
    return rc != WASMOS_ERR_NONE ? rc : LIBLZMA_NEXT_STREAM;
}

/* Decodes until the input ends, the output fills, a stream ends with no
 * input after it, or a failure: WASMOS_ERR_NONE, WASMOS_LZMA_END or the
 * failure. With `finish`, input that ends inside a stream with room left in
 * the output is TRUNCATED. */
static int32_t liblzma_decode(liblzma_decoder_t* d, int finish) {
    for (;;) {
        if (d->between) {
            int32_t rc = liblzma_between(d, finish);
            if (rc != LIBLZMA_NEXT_STREAM) {
                return rc;
            }
        }
        if (d->lz.avail_in == 0u && d->lz.avail_out == 0u) {
            return WASMOS_ERR_NONE;
        }
        size_t in_before = d->lz.avail_in;
        size_t out_before = d->lz.avail_out;
        lzma_ret ret = lzma_code(&d->lz, LZMA_RUN);
        if (ret == LZMA_STREAM_END) {
            d->between = 1u;
            continue;
        }
        if (ret != LZMA_OK && ret != LZMA_BUF_ERROR) {
            return liblzma_error(ret);
        }
        if (finish && d->lz.avail_in == 0u && d->lz.avail_out != 0u) {
            /* lzma_code moves all it can per call: one more call that moves
             * nothing shows the stream wants input there is none of. */
            if (d->lz.avail_in != in_before || d->lz.avail_out != out_before) {
                continue;
            }
            return WASMOS_ERR_LZMA_TRUNCATED;
        }
        return WASMOS_ERR_NONE;
    }
}

uint32_t wasmos_lzma_bound(uint32_t len) {
    size_t bound = lzma_stream_buffer_bound((size_t)len);
    return bound == 0u || (uint64_t)bound > UINT32_MAX ? 0u : (uint32_t)bound;
}

int32_t wasmos_lzma_compress(uint32_t preset, uint32_t check, const uint8_t* src, uint32_t len,
                             uint8_t* dst, uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!liblzma_preset_ok(preset) || !liblzma_check_ok(check) || !liblzma_buffer_ok(src, len) ||
        !liblzma_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    size_t pos = 0u;
    lzma_ret ret = lzma_easy_buffer_encode(
        preset, (lzma_check)check, &g_liblzma_allocator, src, (size_t)len, dst, &pos, (size_t)cap);
    if (ret == LZMA_BUF_ERROR) {
        return WASMOS_ERR_LZMA_NO_SPACE;
    }
    if (ret != LZMA_OK) {
        return ret == LZMA_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_LZMA_FAILED;
    }
    *out_len = (uint32_t)pos;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_lzma_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                               uint32_t memlimit, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!liblzma_buffer_ok(src, len) || !liblzma_buffer_ok(dst, cap) || memlimit == 0u) {
        return WASMOS_INVAL;
    }
    liblzma_decoder_t d;
    memset(&d, 0, sizeof(d));
    liblzma_stream_init(&d.lz);
    d.memlimit = memlimit;
    int32_t rc = liblzma_decoder_init(&d);
    if (rc != WASMOS_ERR_NONE) {
        lzma_end(&d.lz);
        return rc;
    }
    d.lz.next_in = src;
    d.lz.avail_in = len;
    d.lz.next_out = dst;
    d.lz.avail_out = cap;
    /* Once `dst` is full, the decoder writes to `spare`: a byte there means
     * the result does not fit. */
    uint8_t spare = 0u;
    int probing = 0;
    for (;;) {
        if (!probing && d.lz.avail_out == 0u) {
            probing = 1;
            d.lz.next_out = &spare;
            d.lz.avail_out = 1u;
        }
        size_t in_before = d.lz.avail_in;
        size_t out_before = d.lz.avail_out;
        rc = liblzma_decode(&d, 1);
        if (probing && d.lz.avail_out == 0u) {
            rc = WASMOS_ERR_LZMA_NO_SPACE;
            break;
        }
        if (rc == WASMOS_LZMA_END) {
            rc = d.lz.avail_in == 0u ? WASMOS_ERR_NONE : WASMOS_ERR_LZMA_TRAILING;
            break;
        }
        if (rc != WASMOS_ERR_NONE) {
            break;
        }
        if (d.lz.avail_in == in_before && d.lz.avail_out == out_before) {
            /* A call that moved nothing would be repeated forever. */
            rc = WASMOS_ERR_LZMA_FAILED;
            break;
        }
    }
    if (rc == WASMOS_ERR_NONE) {
        *out_len = probing ? cap : cap - (uint32_t)d.lz.avail_out;
    }
    lzma_end(&d.lz);
    return rc;
}

int32_t wasmos_lzma_compress_new(uint32_t preset, uint32_t check, wasmos_lzma_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (!liblzma_preset_ok(preset) || !liblzma_check_ok(check)) {
        return WASMOS_INVAL;
    }
    wasmos_lzma_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    liblzma_stream_init(&stream->lz);
    lzma_ret ret = lzma_easy_encoder(&stream->lz, preset, (lzma_check)check);
    if (ret != LZMA_OK) {
        lzma_end(&stream->lz);
        free(stream);
        return ret == LZMA_MEM_ERROR ? WASMOS_NOMEM : WASMOS_ERR_LZMA_FAILED;
    }
    stream->compressing = 1u;
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_lzma_decompress_new(wasmos_lzma_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    wasmos_lzma_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    liblzma_stream_init(&stream->decoder.lz);
    stream->decoder.memlimit = WASMOS_LZMA_MEMLIMIT_DEFAULT;
    int32_t rc = liblzma_decoder_init(&stream->decoder);
    if (rc != WASMOS_ERR_NONE) {
        lzma_end(&stream->decoder.lz);
        free(stream);
        return rc;
    }
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_lzma_set_memlimit(wasmos_lzma_stream_t* stream, uint32_t memlimit) {
    if (stream == NULL || stream->compressing || stream->stepped || memlimit == 0u) {
        return WASMOS_INVAL;
    }
    stream->decoder.memlimit = memlimit;
    /* The decoder has read nothing yet and holds no block: a fresh start
     * takes the limit. */
    return liblzma_decoder_init(&stream->decoder);
}

void wasmos_lzma_free(wasmos_lzma_stream_t* stream) {
    if (stream == NULL) {
        return;
    }
    lzma_end(stream->compressing ? &stream->lz : &stream->decoder.lz);
    free(stream);
}

/* One lzma_code call in its LZMA_SYNC_FLUSH or LZMA_FINISH sequence, which
 * requires avail_in to stay the input that sequence covers (common.c,
 * lzma_code: LZMA_PROG_ERROR otherwise); bytes beyond it stay with the
 * caller for now. Returns liblzma's answer. */
static lzma_ret liblzma_compress_covered(wasmos_lzma_stream_t* s, lzma_action action) {
    size_t beyond = s->lz.avail_in - s->covered;
    s->lz.avail_in = s->covered;
    lzma_ret ret = lzma_code(&s->lz, action);
    s->covered = (uint32_t)s->lz.avail_in;
    s->lz.avail_in += beyond;
    return ret;
}

/* One compressing step; `mode` is valid. A step that passes
 * WASMOS_LZMA_FINISH locks the stream into finishing at once, covering the
 * step's input (finish_left), whether or not a flush is still pending or the
 * output has room; liblzma starts its LZMA_FINISH sequence once the flush is
 * written. LZMA_BUF_ERROR, liblzma's answer to a second call in a row that
 * moved nothing, is not a failure. */
static int32_t liblzma_compress_step(wasmos_lzma_stream_t* s, uint32_t mode) {
    if (s->finishing && (mode != WASMOS_LZMA_FINISH || s->lz.avail_in != s->finish_left)) {
        return WASMOS_INVAL;
    }
    if (s->flushing && s->lz.avail_in < s->covered) {
        return WASMOS_INVAL;
    }
    if (mode == WASMOS_LZMA_FINISH && !s->finishing) {
        s->finishing = 1u;
        s->finish_left = (uint32_t)s->lz.avail_in;
    }
    int flushed = 0;
    for (;;) {
        if (!s->lz_finishing && !s->flushing) {
            if (s->finishing) {
                s->lz_finishing = 1u;
                s->covered = (uint32_t)s->lz.avail_in;
            } else if (mode == WASMOS_LZMA_FLUSH && !(flushed && s->lz.avail_in == 0u)) {
                s->flushing = 1u;
                s->covered = (uint32_t)s->lz.avail_in;
            } else {
                if (s->lz.avail_in == 0u || s->lz.avail_out == 0u) {
                    return WASMOS_ERR_NONE;
                }
                lzma_ret ret = lzma_code(&s->lz, LZMA_RUN);
                if (ret == LZMA_OK || ret == LZMA_BUF_ERROR) {
                    return WASMOS_ERR_NONE;
                }
                return s->sticky = liblzma_error(ret);
            }
        }
        if (s->lz.avail_out == 0u) {
            return WASMOS_ERR_NONE;
        }
        lzma_ret ret = liblzma_compress_covered(s, s->lz_finishing ? LZMA_FINISH : LZMA_SYNC_FLUSH);
        if (ret == LZMA_OK || ret == LZMA_BUF_ERROR) {
            /* The output filled before the flush or the stream was written. */
            return WASMOS_ERR_NONE;
        }
        if (ret != LZMA_STREAM_END) {
            return s->sticky = liblzma_error(ret);
        }
        if (s->lz_finishing) {
            return s->sticky = WASMOS_LZMA_END;
        }
        s->flushing = 0u;
        flushed = 1;
    }
}

int32_t wasmos_lzma_step(wasmos_lzma_stream_t* stream, const uint8_t* src, uint32_t len,
                         uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                         uint32_t mode) {
    if (consumed != NULL) {
        *consumed = 0u;
    }
    if (produced != NULL) {
        *produced = 0u;
    }
    if (stream == NULL || consumed == NULL || produced == NULL || !liblzma_buffer_ok(src, len) ||
        !liblzma_buffer_ok(dst, cap) || mode > WASMOS_LZMA_FINISH) {
        return WASMOS_INVAL;
    }
    if (stream->sticky != 0) {
        return stream->sticky;
    }
    stream->stepped = 1u;
    lzma_stream* lz = stream->compressing ? &stream->lz : &stream->decoder.lz;
    lz->next_in = src;
    lz->avail_in = len;
    lz->next_out = dst;
    lz->avail_out = cap;
    int32_t rc;
    if (stream->compressing) {
        rc = liblzma_compress_step(stream, mode);
    } else {
        rc = liblzma_decode(&stream->decoder, mode == WASMOS_LZMA_FINISH);
        if (rc != WASMOS_ERR_NONE) {
            stream->sticky = rc;
        }
    }
    *consumed = len - (uint32_t)lz->avail_in;
    *produced = cap - (uint32_t)lz->avail_out;
    if (stream->compressing && stream->finishing && rc != WASMOS_INVAL) {
        stream->finish_left -= *consumed;
    }
    /* The buffers are the caller's for this step only. */
    lz->next_in = NULL;
    lz->avail_in = 0u;
    lz->next_out = NULL;
    lz->avail_out = 0u;
    return rc;
}
