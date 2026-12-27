/* libzstd.c - wasmos/libzstd.h over zstd (libs/zstd, vendored unmodified).
 * One-shot decompression runs zstd's streaming decoder over the whole input
 * with a stable output buffer, which tells a frame cut short (input
 * consumed, the frame not ended) from a corrupt one -- zstd's one-shot
 * decoder reports both as srcSize_wrong when the cut falls in a header --
 * and decodes into `dst` without a window buffer of its own. Every zstd
 * error code is mapped to a packed code here; none crosses the library
 * boundary. */

#define ZSTD_STATIC_LINKING_ONLY /* ZSTD_TARGETLENGTH_MAX, ZSTD_d_stableOutBuffer, ... */
/* libzstd.wlp compiles with hidden visibility (src/libzstd/BUILD.py); the
 * API of wasmos/libzstd.h is exported, as zstd.h's is (ZSTDLIB_VISIBLE). */
#pragma GCC visibility push(default)
#include "wasmos/libzstd.h"
#pragma GCC visibility pop

#include <stdlib.h>

#include "wasmos/api.h"
#include "zstd.h"
#include "zstd_errors.h"

_Static_assert(WASMOS_ZSTD_LEVEL_MIN == -ZSTD_TARGETLENGTH_MAX,
               "WASMOS_ZSTD_LEVEL_MIN is ZSTD_minCLevel()");
_Static_assert(ZSTD_WINDOWLOG_LIMIT_DEFAULT == 27, "the window limit libzstd.h documents");

/* The allocator of every zstd context the library makes, and so of all of
 * zstd's memory (ZSTD_customMem): libc's malloc and free, unless
 * LIBZSTD_MALLOC and LIBZSTD_FREE name others -- tests/unit/test_libzstd.c
 * compiles this file with a pair that records allocation sizes. */
#ifdef LIBZSTD_MALLOC
void* LIBZSTD_MALLOC(size_t size);
void LIBZSTD_FREE(void* ptr);
#else
#define LIBZSTD_MALLOC malloc
#define LIBZSTD_FREE free
#endif

static void* libzstd_alloc(void* opaque, size_t size) {
    (void)opaque;
    return LIBZSTD_MALLOC(size);
}

static void libzstd_dealloc(void* opaque, void* ptr) {
    (void)opaque;
    LIBZSTD_FREE(ptr);
}

static const ZSTD_customMem k_libzstd_mem = {libzstd_alloc, libzstd_dealloc, NULL};

struct wasmos_zstd_stream {
    ZSTD_CCtx* cctx;   /* a compressing stream's context, else NULL */
    ZSTD_DCtx* dctx;   /* a decompressing stream's context, else NULL */
    uint8_t finishing; /* 1 once a compressing step passed WASMOS_ZSTD_FINISH */
    uint8_t stepped;   /* 1 once a step reached zstd */
    int32_t sticky;    /* WASMOS_ZSTD_END or the failure a step answered, else 0 */
};

/* zstd's own range, which libzstd.h names as WASMOS_ZSTD_LEVEL_MIN and _MAX. */
static int libzstd_level_ok(int32_t level) {
    return level >= ZSTD_minCLevel() && level <= ZSTD_maxCLevel();
}

/* A NULL buffer is a valid empty one only. */
static int libzstd_buffer_ok(const void* buf, uint32_t len) {
    return buf != NULL || len == 0u;
}

/* The packed code of a failed decompression or frame query. Whatever zstd
 * reports other than an allocation failure, a dictionary or a window it does
 * not take is something wrong with the frame. */
static int32_t libzstd_decode_error(size_t ret) {
    switch (ZSTD_getErrorCode(ret)) {
    case ZSTD_error_memory_allocation:
        return WASMOS_NOMEM;
    case ZSTD_error_dictionary_wrong:
    case ZSTD_error_dictionary_corrupted:
        return WASMOS_ERR_ZSTD_DICTIONARY;
    case ZSTD_error_frameParameter_windowTooLarge:
        return WASMOS_ERR_ZSTD_TOO_LARGE;
    default:
        return WASMOS_ERR_ZSTD_DATA;
    }
}

/* The packed code of a failed compression. */
static int32_t libzstd_encode_error(size_t ret) {
    switch (ZSTD_getErrorCode(ret)) {
    case ZSTD_error_memory_allocation:
        return WASMOS_NOMEM;
    case ZSTD_error_dstSize_tooSmall:
        return WASMOS_ERR_ZSTD_NO_SPACE;
    default:
        return WASMOS_ERR_ZSTD_FAILED;
    }
}

/* A compression context at `level` whose frames carry a content checksum. */
static ZSTD_CCtx* libzstd_cctx(int32_t level) {
    ZSTD_CCtx* cctx = ZSTD_createCCtx_advanced(k_libzstd_mem);
    if (cctx == NULL) {
        return NULL;
    }
    if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1))) {
        ZSTD_freeCCtx(cctx);
        return NULL;
    }
    return cctx;
}

uint32_t wasmos_zstd_bound(uint32_t len) {
    size_t bound = ZSTD_compressBound(len);
    if (ZSTD_isError(bound) || bound > UINT32_MAX) {
        return 0u;
    }
    return (uint32_t)bound;
}

int32_t wasmos_zstd_compress(int32_t level, const uint8_t* src, uint32_t len, uint8_t* dst,
                             uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    if (!libzstd_level_ok(level) || !libzstd_buffer_ok(src, len) || !libzstd_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    ZSTD_CCtx* cctx = libzstd_cctx(level);
    if (cctx == NULL) {
        return WASMOS_NOMEM;
    }
    size_t ret = ZSTD_compress2(cctx, dst, cap, src, len);
    ZSTD_freeCCtx(cctx);
    if (ZSTD_isError(ret)) {
        return libzstd_encode_error(ret);
    }
    *out_len = (uint32_t)ret;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                               uint32_t* out_len) {
    if (out_len == NULL || !libzstd_buffer_ok(src, len) || !libzstd_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    ZSTD_DCtx* dctx = ZSTD_createDCtx_advanced(k_libzstd_mem);
    if (dctx == NULL) {
        return WASMOS_NOMEM;
    }
    /* A stable output buffer (ZSTD_d_stableOutBuffer): the decoder writes
     * straight into `dst` and keeps its window there, so it allocates no
     * buffer of the window's size, only one block of input; a block that
     * does not fit in what is left of `dst` is dstSize_tooSmall. */
    size_t set = ZSTD_DCtx_setParameter(dctx, ZSTD_d_stableOutBuffer, 1);
    if (ZSTD_isError(set)) {
        ZSTD_freeDCtx(dctx);
        return WASMOS_ERR_ZSTD_FAILED;
    }
    ZSTD_inBuffer in = {src, len, 0u};
    ZSTD_outBuffer out = {dst, cap, 0u};
    int32_t rc;
    for (;;) {
        size_t in_before = in.pos;
        size_t out_before = out.pos;
        size_t ret = ZSTD_decompressStream(dctx, &out, &in);
        if (ZSTD_isError(ret)) {
            rc = ZSTD_getErrorCode(ret) == ZSTD_error_dstSize_tooSmall ? WASMOS_ERR_ZSTD_NO_SPACE
                                                                       : libzstd_decode_error(ret);
            break;
        }
        if (in.pos == in.size) {
            /* Everything read: the last frame ended, its content all in
             * `dst`, or it did not end (the decoder holds no output back). */
            rc = ret == 0u ? WASMOS_ERR_NONE : WASMOS_ERR_ZSTD_TRUNCATED;
            break;
        }
        if (in.pos == in_before && out.pos == out_before) {
            /* zstd moves input or output, or fails, on every call with input
             * left. */
            rc = WASMOS_ERR_ZSTD_FAILED;
            break;
        }
    }
    ZSTD_freeDCtx(dctx);
    if (rc == WASMOS_ERR_NONE) {
        *out_len = (uint32_t)out.pos;
    }
    return rc;
}

int32_t wasmos_zstd_content_size(const uint8_t* src, uint32_t len, uint64_t* out) {
    if (out == NULL || !libzstd_buffer_ok(src, len)) {
        return WASMOS_INVAL;
    }
    *out = 0u;
    ZSTD_FrameHeader header;
    size_t ret = ZSTD_getFrameHeader(&header, src, len);
    if (ZSTD_isError(ret)) {
        return libzstd_decode_error(ret);
    }
    if (ret != 0u) {
        /* The header needs `ret` bytes. */
        return WASMOS_ERR_ZSTD_TRUNCATED;
    }
    if (header.frameType == ZSTD_skippableFrame) {
        return WASMOS_ERR_NONE;
    }
    if (header.frameContentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
        return WASMOS_ERR_ZSTD_SIZE_UNKNOWN;
    }
    *out = header.frameContentSize;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_frame_length(const uint8_t* src, uint32_t len, uint32_t* out) {
    if (out == NULL || !libzstd_buffer_ok(src, len)) {
        return WASMOS_INVAL;
    }
    *out = 0u;
    size_t ret = ZSTD_findFrameCompressedSize(src, len);
    if (ZSTD_isError(ret)) {
        /* srcSize_wrong is the frame running past `len` (zstd_decompress.c,
         * ZSTD_findFrameSizeInfo). */
        return ZSTD_getErrorCode(ret) == ZSTD_error_srcSize_wrong ? WASMOS_ERR_ZSTD_TRUNCATED
                                                                  : libzstd_decode_error(ret);
    }
    *out = (uint32_t)ret;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_compress_new(int32_t level, wasmos_zstd_stream_t** out) {
    if (out == NULL || !libzstd_level_ok(level)) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    wasmos_zstd_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    stream->cctx = libzstd_cctx(level);
    if (stream->cctx == NULL) {
        free(stream);
        return WASMOS_NOMEM;
    }
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_decompress_new(wasmos_zstd_stream_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    wasmos_zstd_stream_t* stream = calloc(1u, sizeof(*stream));
    if (stream == NULL) {
        return WASMOS_NOMEM;
    }
    stream->dctx = ZSTD_createDCtx_advanced(k_libzstd_mem);
    if (stream->dctx == NULL) {
        free(stream);
        return WASMOS_NOMEM;
    }
    *out = stream;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_set_window_max(wasmos_zstd_stream_t* stream, uint32_t window_log) {
    if (stream == NULL || stream->dctx == NULL || stream->stepped ||
        window_log < WASMOS_ZSTD_WINDOW_LOG_MIN || window_log > WASMOS_ZSTD_WINDOW_LOG_MAX) {
        return WASMOS_INVAL;
    }
    size_t ret = ZSTD_DCtx_setParameter(stream->dctx, ZSTD_d_windowLogMax, (int)window_log);
    return ZSTD_isError(ret) ? WASMOS_INVAL : WASMOS_ERR_NONE;
}

void wasmos_zstd_free(wasmos_zstd_stream_t* stream) {
    if (stream == NULL) {
        return;
    }
    ZSTD_freeCCtx(stream->cctx);
    ZSTD_freeDCtx(stream->dctx);
    free(stream);
}

/* One compressing step; `mode` is valid. */
static int32_t libzstd_compress_step(wasmos_zstd_stream_t* stream, ZSTD_inBuffer* in,
                                     ZSTD_outBuffer* out, uint32_t mode) {
    if (mode == WASMOS_ZSTD_FINISH) {
        stream->finishing = 1u;
    } else if (stream->finishing) {
        return WASMOS_INVAL;
    }
    ZSTD_EndDirective directive = mode == WASMOS_ZSTD_FINISH  ? ZSTD_e_end
                                  : mode == WASMOS_ZSTD_FLUSH ? ZSTD_e_flush
                                                              : ZSTD_e_continue;
    size_t ret = ZSTD_compressStream2(stream->cctx, out, in, directive);
    if (ZSTD_isError(ret)) {
        return stream->sticky = libzstd_encode_error(ret);
    }
    /* With ZSTD_e_end, 0 is the frame written whole (zstd.h,
     * ZSTD_compressStream2). */
    if (directive == ZSTD_e_end && ret == 0u) {
        return stream->sticky = WASMOS_ZSTD_END;
    }
    return WASMOS_ERR_NONE;
}

/* One decompressing step; `mode` is valid. */
static int32_t libzstd_decompress_step(wasmos_zstd_stream_t* stream, ZSTD_inBuffer* in,
                                       ZSTD_outBuffer* out, uint32_t mode) {
    if (in->size == 0u && out->size == 0u) {
        return WASMOS_ERR_NONE;
    }
    size_t ret = ZSTD_decompressStream(stream->dctx, out, in);
    if (ZSTD_isError(ret)) {
        return stream->sticky = libzstd_decode_error(ret);
    }
    /* 0 is the frame decoded and its content flushed whole (zstd.h,
     * ZSTD_decompressStream); the decoder stops at the frame's end. */
    if (ret == 0u) {
        return stream->sticky = WASMOS_ZSTD_END;
    }
    if (mode == WASMOS_ZSTD_FINISH && in->pos == in->size && out->pos < out->size) {
        return stream->sticky = WASMOS_ERR_ZSTD_TRUNCATED;
    }
    return WASMOS_ERR_NONE;
}

int32_t wasmos_zstd_step(wasmos_zstd_stream_t* stream, const uint8_t* src, uint32_t len,
                         uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                         uint32_t mode) {
    if (consumed != NULL) {
        *consumed = 0u;
    }
    if (produced != NULL) {
        *produced = 0u;
    }
    if (stream == NULL || consumed == NULL || produced == NULL || !libzstd_buffer_ok(src, len) ||
        !libzstd_buffer_ok(dst, cap) || mode > WASMOS_ZSTD_FINISH) {
        return WASMOS_INVAL;
    }
    if (stream->sticky != 0) {
        return stream->sticky;
    }
    stream->stepped = 1u;
    ZSTD_inBuffer in = {src, len, 0u};
    ZSTD_outBuffer out = {dst, cap, 0u};
    int32_t rc = stream->cctx != NULL ? libzstd_compress_step(stream, &in, &out, mode)
                                      : libzstd_decompress_step(stream, &in, &out, mode);
    *consumed = (uint32_t)in.pos;
    *produced = (uint32_t)out.pos;
    return rc;
}
