#ifndef LIBCOMPRESS_INTERNAL_H
#define LIBCOMPRESS_INTERNAL_H

/* libcompress_internal.h - what the files of libcompress share: the stream
 * (codec.c), which both the stream API and the zip codec streams
 * (zip_codec.c) decode and encode through, and the zip archive's view of it
 * (zip.c).
 *
 * The build defines HAVE_ZSTD, HAVE_BZIP2 and HAVE_LZMA for each codec
 * library it carries (scripts/buildgen/minizip_sources.py); deflate, zlib and
 * gzip are always there. */

#include <stddef.h>
#include <stdint.h>

/* libcompress.wlp compiles with hidden visibility (src/libcompress/BUILD.py);
 * the API of wasmos/libcompress.h is exported, nothing else -- minizip-ng's
 * functions stay internal. */
#pragma GCC visibility push(default)
#include "wasmos/libcompress.h"
#pragma GCC visibility pop

#ifdef HAVE_LZMA
#include "lzma.h"
#endif

/* The stream method of zip method 14 (APPNOTE 5.8.8): an LZMA1 stream after
 * a 4-byte header (LZMA SDK version, properties size) and the 5 property
 * bytes, without .lzma's 8-byte uncompressed size. Only the zip codec
 * streams make it. */
#define LC_METHOD_ZIP_LZMA 8u

/* AUTO's lookahead: the longest magic it decides by (xz's six bytes). */
#define LC_MAGIC_MAX 6u

struct wasmos_compress_stream {
    uint32_t method;            /* a WASMOS_COMPRESS_* method or LC_METHOD_ZIP_LZMA */
    uint8_t decode;             /* 1 for a decompressing stream */
    uint8_t deciding;           /* 1 while an AUTO stream gathers its magic */
    uint8_t stepped;            /* 1 once a step moved the stream */
    uint8_t opened;             /* 1 once the codec below is made */
    uint8_t between;            /* zstd decoding: a frame ended, the next not begun */
    int32_t level;              /* an encoder's level, WASMOS_COMPRESS_LEVEL_DEFAULT resolved */
    uint32_t limit;             /* a decoder's memory limit, in bytes */
    int32_t sticky;             /* WASMOS_COMPRESS_END or the failure a step answered, else 0 */
    void* codec;                /* the codec library's stream (wasmos_z, _zstd, _bz2, _lzma) */
    uint8_t held[LC_MAGIC_MAX]; /* AUTO: the bytes its magic was decided by */
    uint8_t held_len;
    uint8_t held_pos; /* the held bytes already fed to the decoder */
    /* Encoding: the FLUSH and FINISH sequencing of libcompress.h, kept here
     * for every method rather than left to the codec libraries, whose rules
     * differ. */
    uint8_t finishing;    /* 1 once a step passed WASMOS_COMPRESS_FINISH */
    uint8_t flushing;     /* 1 while a FLUSH is not yet consumed and written */
    uint32_t finish_left; /* the input that FINISH still covers */
    uint32_t covered;     /* the input the pending FLUSH still covers */
#ifdef HAVE_LZMA
    lzma_stream lz;  /* WASMOS_COMPRESS_LZMA and LC_METHOD_ZIP_LZMA */
    uint8_t lz_open; /* 1 once lz is a coder */
    /* LC_METHOD_ZIP_LZMA: decoding, the zip header gathered and then the
     * .lzma header made of it, fed to the decoder ahead of the data;
     * encoding, the zip header made of the encoder's .lzma header, written
     * ahead of the data. */
    uint8_t zip_hdr[9];
    uint8_t zip_hdr_len;
    uint8_t hdr[13];
    uint8_t hdr_len;
    uint8_t hdr_pos;
    uint64_t known_size; /* decoding zip method 14: the entry's size, or UINT64_MAX */
#endif
};

typedef struct wasmos_compress_stream lc_stream_t;

/* 1 when this build carries stream method `method`. */
int lc_method_carried(uint32_t method);

/* Makes a stream as wasmos_compress_new does, LC_METHOD_ZIP_LZMA included,
 * with decoders limited to `limit` bytes. */
int32_t lc_stream_new(uint32_t method, uint32_t direction, int32_t level, uint32_t limit,
                      lc_stream_t** out);

/* Tells an LC_METHOD_ZIP_LZMA decoder the entry's uncompressed size
 * (UINT64_MAX: unknown, the stream ends with an end marker). Before its
 * first step only. */
void lc_stream_set_known_size(lc_stream_t* stream, uint64_t size);

#endif /* LIBCOMPRESS_INTERNAL_H */
