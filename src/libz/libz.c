/* libz.c - wasmos/libz.h over zlib-ng in zlib-compat mode (libs/zlib-ng,
 * vendored unmodified). The format of a stream is the windowBits zlib's
 * deflateInit2 and inflateInit2 take (zlib.h): 15 is zlib, -15 raw deflate,
 * 15 + 16 gzip and, for inflate, 15 + 32 zlib or gzip by header. Every zlib
 * return code is mapped to a packed code here; none crosses the library
 * boundary. */

#include "wasmos/libz.h"

#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "zlib.h"

/* zlib's largest window, 32 KiB (RFC 1951 3.2.5). */
#define LIBZ_WINDOW_BITS 15
/* deflateInit2's memLevel default (zlib.h). */
#define LIBZ_MEM_LEVEL 8
/* The bytes a zlib and a gzip container add around the deflate data
 * (RFC 1950 2.2, RFC 1952 2.3 without optional fields). */
#define LIBZ_ZLIB_WRAP 6u
#define LIBZ_GZIP_WRAP 18u

/* The first byte of every gzip member (RFC 1952 2.3.1, ID1). */
#define LIBZ_GZIP_ID1 0x1fu

struct wasmos_z_stream {
    z_stream zs;
    /* A decompressing stream of WASMOS_Z_GZIP or _AUTO: inflate fills it in
     * as it reads a member's header (inflateGetHeader); `done` is 1 once a
     * gzip header was read, -1 for a zlib stream. */
    gz_header head;
    uint8_t deflating;    /* 1 for a compressing stream */
    uint8_t finishing;    /* 1 once a compressing step passed WASMOS_Z_FINISH */
    uint8_t input_closed; /* 1 once a FINISH step consumed all its input */
    uint8_t members;      /* 1 for a decompressing WASMOS_Z_GZIP or _AUTO stream */
    uint8_t between;      /* 1 after a gzip member's end, before what follows */
    uint8_t ended;        /* 1 once the stream answered WASMOS_Z_END */
};

/* windowBits for `format`, or 0 for one the direction does not take. */
static int libz_window_bits(uint32_t format, int inflating) {
    switch (format) {
    case WASMOS_Z_DEFLATE:
        return -LIBZ_WINDOW_BITS;
    case WASMOS_Z_ZLIB:
        return LIBZ_WINDOW_BITS;
    case WASMOS_Z_GZIP:
        return LIBZ_WINDOW_BITS + 16;
    case WASMOS_Z_AUTO:
        return inflating ? LIBZ_WINDOW_BITS + 32 : 0;
    default:
        return 0;
    }
}

static int libz_level_ok(int32_t level) {
    return level == WASMOS_Z_LEVEL_DEFAULT || (level >= 0 && level <= WASMOS_Z_LEVEL_MAX);
}

/* A NULL buffer is a valid empty one only. */
static int libz_buffer_ok(const void* buf, uint32_t len) {
    return buf != NULL || len == 0u;
}

/* The packed code of a zlib failure (a return below Z_OK other than
 * Z_BUF_ERROR, which callers handle as "no progress"). */
static int32_t libz_error(int ret) {
    switch (ret) {
    case Z_DATA_ERROR:
        return WASMOS_ERR_ZLIB_DATA;
    case Z_NEED_DICT:
        return WASMOS_ERR_ZLIB_DICTIONARY;
    case Z_MEM_ERROR:
        return WASMOS_NOMEM;
    default:
        return WASMOS_ERR_ZLIB_FAILED;
    }
}

/* zlib reads from next_in through a non-const pointer it never writes
 * through (zlib.h, z_stream.next_in). */
static Bytef* libz_input(const uint8_t* src) {
    return (Bytef*)(uintptr_t)src;
}

/* The output pointer for `dst`: deflate and inflate refuse a NULL next_out
 * even with avail_out 0 (zlib.h), so an empty output points at a byte
 * nothing writes. */
static uint8_t g_libz_no_output;

static Bytef* libz_output(uint8_t* dst) {
    return dst ? dst : &g_libz_no_output;
}

uint32_t wasmos_z_bound(uint32_t format, uint32_t len) {
    uint32_t wrap;
    switch (format) {
    case WASMOS_Z_DEFLATE:
        wrap = 0u;
        break;
    case WASMOS_Z_ZLIB:
        wrap = LIBZ_ZLIB_WRAP;
        break;
    case WASMOS_Z_GZIP:
        wrap = LIBZ_GZIP_WRAP;
        break;
    default:
        return 0u;
    }
    /* compressBound is the zlib container's bound; on wasm32 its unsigned
     * long is 32 bits wide and wraps for an input near 4 GiB, which leaves it
     * below the input. */
    const uint64_t zlib_bound = (uint64_t)compressBound((uLong)len);
    if (zlib_bound < len) {
        return 0u;
    }
    const uint64_t bound = zlib_bound - LIBZ_ZLIB_WRAP + wrap;
    return bound > UINT32_MAX ? 0u : (uint32_t)bound;
}

int32_t wasmos_z_compress(uint32_t format, int32_t level, const uint8_t* src, uint32_t len,
                          uint8_t* dst, uint32_t cap, uint32_t* out_len) {
    if (!out_len) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    const int bits = libz_window_bits(format, 0);
    if (bits == 0 || !libz_level_ok(level) || !libz_buffer_ok(src, len) ||
        !libz_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    int ret = deflateInit2(&zs, level, Z_DEFLATED, bits, LIBZ_MEM_LEVEL, Z_DEFAULT_STRATEGY);
    if (ret != Z_OK) {
        return libz_error(ret);
    }
    zs.next_in = libz_input(src);
    zs.avail_in = len;
    zs.next_out = libz_output(dst);
    zs.avail_out = cap;
    ret = deflate(&zs, Z_FINISH);
    const uint32_t written = (uint32_t)zs.total_out;
    deflateEnd(&zs);
    if (ret == Z_STREAM_END) {
        *out_len = written;
        return WASMOS_ERR_NONE;
    }
    /* Z_OK or Z_BUF_ERROR: the output filled before the stream was whole. */
    return ret == Z_OK || ret == Z_BUF_ERROR ? WASMOS_ERR_ZLIB_NO_SPACE : libz_error(ret);
}

/* Whether the unread input after a gzip member begins another: its first
 * byte is ID1. inflate then reads the rest of the header and answers a byte
 * that is no gzip header with Z_DATA_ERROR. */
static int libz_next_member(const z_stream* zs) {
    return zs->avail_in != 0u && zs->next_in[0] == LIBZ_GZIP_ID1;
}

int32_t wasmos_z_decompress(uint32_t format, const uint8_t* src, uint32_t len, uint8_t* dst,
                            uint32_t cap, uint32_t* out_len) {
    if (!out_len) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    const int bits = libz_window_bits(format, 1);
    if (bits == 0 || !libz_buffer_ok(src, len) || !libz_buffer_ok(dst, cap)) {
        return WASMOS_INVAL;
    }
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    int ret = inflateInit2(&zs, bits);
    if (ret != Z_OK) {
        return libz_error(ret);
    }
    /* Gzip input may hold several members, back to back (RFC 1952 2.2). */
    const int members = format == WASMOS_Z_GZIP || (format == WASMOS_Z_AUTO && len >= 2u &&
                                                    src[0] == LIBZ_GZIP_ID1 && src[1] == 0x8bu);
    zs.next_in = libz_input(src);
    zs.avail_in = len;
    zs.next_out = libz_output(dst);
    zs.avail_out = cap;
    /* Once `dst` is full, inflate writes to `spare`: a byte there means the
     * result does not fit. */
    uint8_t spare = 0u;
    int probing = 0;
    int32_t rc;
    for (;;) {
        if (!probing && zs.avail_out == 0u) {
            probing = 1;
            zs.next_out = &spare;
            zs.avail_out = 1u;
        }
        ret = inflate(&zs, Z_FINISH);
        if (probing && zs.avail_out == 0u) {
            rc = WASMOS_ERR_ZLIB_NO_SPACE;
            break;
        }
        if (ret == Z_STREAM_END) {
            if (zs.avail_in == 0u) {
                rc = WASMOS_ERR_NONE;
                break;
            }
            if (!members || !libz_next_member(&zs)) {
                rc = WASMOS_ERR_ZLIB_TRAILING;
                break;
            }
            /* inflateReset keeps the window bits and the output pointer. */
            ret = inflateReset(&zs);
            if (ret != Z_OK) {
                rc = libz_error(ret);
                break;
            }
            continue;
        }
        if (ret != Z_OK && ret != Z_BUF_ERROR) {
            rc = libz_error(ret);
            break;
        }
        if (zs.avail_out != 0u) {
            /* Room was left, so inflate stopped for want of input. */
            rc = WASMOS_ERR_ZLIB_TRUNCATED;
            break;
        }
    }
    if (rc == WASMOS_ERR_NONE) {
        *out_len = probing ? cap : cap - (uint32_t)zs.avail_out;
    }
    inflateEnd(&zs);
    return rc;
}

uint32_t wasmos_z_crc32(uint32_t crc, const uint8_t* buf, uint32_t len) {
    if (!buf) {
        return crc;
    }
    return (uint32_t)crc32((uLong)crc, buf, len);
}

uint32_t wasmos_z_adler32(uint32_t adler, const uint8_t* buf, uint32_t len) {
    if (!buf) {
        return adler;
    }
    return (uint32_t)adler32((uLong)adler, buf, len);
}

int32_t wasmos_z_deflate_new(uint32_t format, int32_t level, wasmos_z_stream_t** out) {
    if (!out) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    const int bits = libz_window_bits(format, 0);
    if (bits == 0 || !libz_level_ok(level)) {
        return WASMOS_INVAL;
    }
    wasmos_z_stream_t* s = (wasmos_z_stream_t*)calloc(1, sizeof(*s));
    if (!s) {
        return WASMOS_NOMEM;
    }
    const int ret =
        deflateInit2(&s->zs, level, Z_DEFLATED, bits, LIBZ_MEM_LEVEL, Z_DEFAULT_STRATEGY);
    if (ret != Z_OK) {
        free(s);
        return libz_error(ret);
    }
    s->deflating = 1u;
    *out = s;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_z_inflate_new(uint32_t format, wasmos_z_stream_t** out) {
    if (!out) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    const int bits = libz_window_bits(format, 1);
    if (bits == 0) {
        return WASMOS_INVAL;
    }
    wasmos_z_stream_t* s = (wasmos_z_stream_t*)calloc(1, sizeof(*s));
    if (!s) {
        return WASMOS_NOMEM;
    }
    const int ret = inflateInit2(&s->zs, bits);
    if (ret != Z_OK) {
        free(s);
        return libz_error(ret);
    }
    if (format == WASMOS_Z_GZIP || format == WASMOS_Z_AUTO) {
        s->members = 1u;
        inflateGetHeader(&s->zs, &s->head);
    }
    *out = s;
    return WASMOS_ERR_NONE;
}

void wasmos_z_free(wasmos_z_stream_t* stream) {
    if (!stream) {
        return;
    }
    if (stream->deflating) {
        deflateEnd(&stream->zs);
    } else {
        inflateEnd(&stream->zs);
    }
    free(stream);
}

/* One deflate step; `flush` is checked by the caller. */
static int32_t libz_deflate_step(wasmos_z_stream_t* s, uint32_t flush) {
    if ((s->finishing && flush != WASMOS_Z_FINISH) || (s->input_closed && s->zs.avail_in != 0u)) {
        return WASMOS_INVAL;
    }
    if (flush == WASMOS_Z_FINISH) {
        s->finishing = 1u;
    }
    const int zflush =
        flush == WASMOS_Z_FINISH ? Z_FINISH : (flush == WASMOS_Z_FLUSH ? Z_SYNC_FLUSH : Z_NO_FLUSH);
    const int ret = deflate(&s->zs, zflush);
    if (flush == WASMOS_Z_FINISH && s->zs.avail_in == 0u) {
        /* deflate is in its FINISH state and refuses input from here on
         * (zlib.h, deflate: Z_FINISH). */
        s->input_closed = 1u;
    }
    if (ret == Z_STREAM_END) {
        s->ended = 1u;
        return WASMOS_Z_END;
    }
    /* Z_BUF_ERROR: no progress was possible, an empty input or a full output. */
    return ret == Z_OK || ret == Z_BUF_ERROR ? WASMOS_ERR_NONE : libz_error(ret);
}

/* Decides what follows a gzip member's end: returns 1 to go on with the
 * next member, else 0 with the step's answer in *answer -- 0 to wait for
 * more input, WASMOS_Z_END, or a failure. */
static int libz_after_member(wasmos_z_stream_t* s, uint32_t flush, int32_t* answer) {
    if (libz_next_member(&s->zs)) {
        /* inflateReset drops the header inflateGetHeader registered. */
        const int ret = inflateReset(&s->zs);
        if (ret != Z_OK) {
            *answer = libz_error(ret);
            return 0;
        }
        memset(&s->head, 0, sizeof(s->head));
        inflateGetHeader(&s->zs, &s->head);
        s->between = 0u;
        return 1;
    }
    if (s->zs.avail_in == 0u && flush != WASMOS_Z_FINISH) {
        /* Nothing after the member yet: more input decides. */
        *answer = WASMOS_ERR_NONE;
        return 0;
    }
    /* Bytes that start no member end the stream, unconsumed. */
    s->ended = 1u;
    *answer = WASMOS_Z_END;
    return 0;
}

/* One inflate step. */
static int32_t libz_inflate_step(wasmos_z_stream_t* s, uint32_t flush) {
    int ret;
    for (;;) {
        int32_t answer;
        if (s->between && !libz_after_member(s, flush, &answer)) {
            return answer;
        }
        ret = inflate(&s->zs, Z_NO_FLUSH);
        if (ret != Z_STREAM_END) {
            break;
        }
        if (!s->members || s->head.done != 1) {
            s->ended = 1u;
            return WASMOS_Z_END;
        }
        s->between = 1u;
    }
    if (ret != Z_OK && ret != Z_BUF_ERROR) {
        return libz_error(ret);
    }
    if (flush == WASMOS_Z_FINISH && s->zs.avail_in == 0u && s->zs.avail_out != 0u) {
        return WASMOS_ERR_ZLIB_TRUNCATED;
    }
    return WASMOS_ERR_NONE;
}

int32_t wasmos_z_step(wasmos_z_stream_t* stream, const uint8_t* src, uint32_t len,
                      uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                      uint32_t flush) {
    if (consumed) {
        *consumed = 0u;
    }
    if (produced) {
        *produced = 0u;
    }
    if (!stream || !consumed || !produced || !libz_buffer_ok(src, len) ||
        !libz_buffer_ok(dst, cap) || flush > WASMOS_Z_FINISH) {
        return WASMOS_INVAL;
    }
    if (stream->ended) {
        return WASMOS_Z_END;
    }
    z_stream* zs = &stream->zs;
    zs->next_in = libz_input(src);
    zs->avail_in = len;
    zs->next_out = libz_output(dst);
    zs->avail_out = cap;
    const int32_t rc =
        stream->deflating ? libz_deflate_step(stream, flush) : libz_inflate_step(stream, flush);
    *consumed = len - (uint32_t)zs->avail_in;
    *produced = cap - (uint32_t)zs->avail_out;
    /* The buffers are the caller's for this step only. */
    zs->next_in = NULL;
    zs->avail_in = 0u;
    zs->next_out = NULL;
    zs->avail_out = 0u;
    return rc;
}
