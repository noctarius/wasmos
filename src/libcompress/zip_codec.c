/* zip_codec.c - the codec streams minizip-ng's mz_zip.c creates for an
 * entry's data, over libcompress's own streams (codec.c), in place of
 * minizip-ng's mz_strm_zlib.c, mz_strm_bzip.c, mz_strm_lzma.c and
 * mz_strm_zstd.c, which the build leaves out (scripts/buildgen/
 * minizip_sources.py). mz_zip.c creates a codec stream by name --
 * mz_stream_zlib_create for method 8, mz_stream_bzip_create for 12,
 * mz_stream_lzma_create for 14 and 95 (told apart by
 * MZ_STREAM_PROP_COMPRESS_METHOD), mz_stream_zstd_create for 93 -- and uses
 * it through mz_stream_vtbl alone, so every entry decodes through the
 * decoder a stream of the same method uses, within the memory limit the
 * archive sets (LC_ZIP_PROP_LIMIT, zip.c).
 *
 * Also mz_os_is_dir_separator, the one platform function mz_zip.c calls.
 *
 * A codec stream reads its input from, or writes its output to, the stream
 * minizip-ng sets as its base. Reading takes no more than
 * MZ_STREAM_PROP_TOTAL_IN_MAX bytes of input, when set, and answers a
 * decoder's failure as its negative WASMOS_ERR_COMPRESS_* code, which
 * mz_zip_entry_read passes through unchanged. */

#include "libcompress_internal.h"

#include <stdlib.h>

#include "mz.h"
#include "mz_os.h"
#include "mz_strm.h"
#include "mz_strm_zlib.h"
#ifdef HAVE_BZIP2
#include "mz_strm_bzip.h"
#endif
#ifdef HAVE_LZMA
#include "mz_strm_lzma.h"
#endif
#ifdef HAVE_ZSTD
#include "mz_strm_zstd.h"
#endif
#include "wasmos/api.h"
#include "zip_internal.h"

/* The input buffered between the base stream and the decoder, or the output
 * between the encoder and the base stream. */
#define LC_ZIP_CODEC_BUFFER (64u << 10)

typedef struct {
    mz_stream stream;      /* vtbl and base, as mz_strm.c requires first */
    uint32_t method;       /* the stream method of the entry's zip method */
    int32_t level;         /* encoding: a level or WASMOS_COMPRESS_LEVEL_DEFAULT */
    uint32_t limit;        /* decoding: the memory limit */
    int32_t mode;          /* MZ_OPEN_MODE_READ or _WRITE while open, else 0 */
    uint8_t writing;       /* 1 once opened for writing, kept after close */
    lc_stream_t* codec;    /* made at the first read or write */
    uint8_t* buffer;       /* LC_ZIP_CODEC_BUFFER bytes while open */
    uint32_t buf_pos;      /* reading: the buffered input consumed */
    uint32_t buf_len;      /* the bytes in the buffer */
    int64_t total_read;    /* reading: bytes read from the base */
    int64_t total_in;      /* writing: bytes handed in */
    int64_t total_out;     /* reading: bytes produced; writing: bytes written to the base */
    int64_t max_total_in;  /* reading: the input bound, 0 for none */
    int64_t max_total_out; /* reading: as minizip-ng sets it, unused */
    int64_t known_size;    /* reading zip method 14: LC_ZIP_PROP_KNOWN_SIZE, else -1 */
    uint8_t input_done;    /* reading: the base has no more input for the entry */
    uint8_t ended;         /* reading: the decoder answered END */
    int32_t error;         /* the failure a call answered, else MZ_OK */
} lc_zip_codec_t;

static int32_t lc_zip_codec_open(void* stream, const char* path, int32_t mode);
static int32_t lc_zip_codec_is_open(void* stream);
static int32_t lc_zip_codec_read(void* stream, void* buf, int32_t size);
static int32_t lc_zip_codec_write(void* stream, const void* buf, int32_t size);
static int64_t lc_zip_codec_tell(void* stream);
static int32_t lc_zip_codec_seek(void* stream, int64_t offset, int32_t origin);
static int32_t lc_zip_codec_close(void* stream);
static int32_t lc_zip_codec_error(void* stream);
static void lc_zip_codec_destroy(void** stream);
static int32_t lc_zip_codec_get_prop(void* stream, int32_t prop, int64_t* value);
static int32_t lc_zip_codec_set_prop(void* stream, int32_t prop, int64_t value);

static void* lc_zip_codec_create_deflate(void);

static mz_stream_vtbl g_lc_zip_codec_vtbl = {
    lc_zip_codec_open,
    lc_zip_codec_is_open,
    lc_zip_codec_read,
    lc_zip_codec_write,
    lc_zip_codec_tell,
    lc_zip_codec_seek,
    lc_zip_codec_close,
    lc_zip_codec_error,
    lc_zip_codec_create_deflate,
    lc_zip_codec_destroy,
    lc_zip_codec_get_prop,
    lc_zip_codec_set_prop,
};

static void* lc_zip_codec_create(uint32_t method) {
    lc_zip_codec_t* z = calloc(1u, sizeof(*z));
    if (z == NULL) {
        return NULL;
    }
    z->stream.vtbl = &g_lc_zip_codec_vtbl;
    z->method = method;
    z->level = WASMOS_COMPRESS_LEVEL_DEFAULT;
    z->limit = WASMOS_COMPRESS_LIMIT_DEFAULT;
    z->max_total_out = -1;
    z->known_size = -1;
    return z;
}

static void* lc_zip_codec_create_deflate(void) {
    return lc_zip_codec_create(WASMOS_COMPRESS_DEFLATE);
}

void* mz_stream_zlib_create(void) {
    return lc_zip_codec_create(WASMOS_COMPRESS_DEFLATE);
}

#ifdef HAVE_BZIP2
void* mz_stream_bzip_create(void) {
    return lc_zip_codec_create(WASMOS_COMPRESS_BZIP2);
}
#endif

#ifdef HAVE_LZMA
/* Method 14 or 95, which MZ_STREAM_PROP_COMPRESS_METHOD then names. */
void* mz_stream_lzma_create(void) {
    return lc_zip_codec_create(LC_METHOD_ZIP_LZMA);
}
#endif

#ifdef HAVE_ZSTD
void* mz_stream_zstd_create(void) {
    return lc_zip_codec_create(WASMOS_COMPRESS_ZSTD);
}
#endif

int32_t mz_os_is_dir_separator(char c) {
    return c == '/';
}

/* Records a failure and answers it as mz_zip.c takes it: a packed
 * WASMOS_ERR_COMPRESS_* code as it is, below every MZ_* code, and a transport
 * code -- whose small values collide with MZ_* codes (WASMOS_NOMEM is
 * MZ_VERSION_ERROR) -- as the MZ_* code of the same meaning. */
static int32_t lc_zip_codec_fail(lc_zip_codec_t* z, int32_t rc) {
    if (rc == WASMOS_NOMEM) {
        rc = MZ_MEM_ERROR;
    } else if (rc == WASMOS_INVAL) {
        rc = MZ_PARAM_ERROR;
    }
    return z->error = rc;
}

static int32_t lc_zip_codec_open(void* stream, const char* path, int32_t mode) {
    lc_zip_codec_t* z = stream;
    (void)path;
    if ((mode & (MZ_OPEN_MODE_READ | MZ_OPEN_MODE_WRITE)) == 0) {
        return MZ_PARAM_ERROR;
    }
    z->buffer = malloc(LC_ZIP_CODEC_BUFFER);
    if (z->buffer == NULL) {
        return MZ_MEM_ERROR;
    }
    z->mode = (mode & MZ_OPEN_MODE_WRITE) ? MZ_OPEN_MODE_WRITE : MZ_OPEN_MODE_READ;
    z->writing = z->mode == MZ_OPEN_MODE_WRITE;
    z->buf_pos = 0u;
    z->buf_len = 0u;
    z->total_read = 0;
    z->total_in = 0;
    z->total_out = 0;
    z->input_done = 0u;
    z->ended = 0u;
    z->error = MZ_OK;
    return MZ_OK;
}

static int32_t lc_zip_codec_is_open(void* stream) {
    lc_zip_codec_t* z = stream;
    return z->mode != 0 ? MZ_OK : MZ_OPEN_ERROR;
}

/* Makes the codec, at the first read or write, once minizip-ng and zip.c
 * have set the properties it is made with. */
static int32_t lc_zip_codec_start(lc_zip_codec_t* z) {
    uint32_t direction =
        z->mode == MZ_OPEN_MODE_READ ? WASMOS_COMPRESS_DECODE : WASMOS_COMPRESS_ENCODE;
    int32_t rc = lc_stream_new(z->method, direction, z->level, z->limit, &z->codec);
    if (rc != WASMOS_ERR_NONE) {
        return lc_zip_codec_fail(z, rc);
    }
    if (z->method == LC_METHOD_ZIP_LZMA && direction == WASMOS_COMPRESS_DECODE) {
        lc_stream_set_known_size(z->codec,
                                 z->known_size >= 0 ? (uint64_t)z->known_size : UINT64_MAX);
    }
    return WASMOS_ERR_NONE;
}

static int32_t lc_zip_codec_read(void* stream, void* buf, int32_t size) {
    lc_zip_codec_t* z = stream;
    if (z->error != MZ_OK) {
        return z->error;
    }
    if (z->mode != MZ_OPEN_MODE_READ || size < 0 || (buf == NULL && size != 0)) {
        return MZ_PARAM_ERROR;
    }
    if (z->ended) {
        return 0;
    }
    if (z->codec == NULL && lc_zip_codec_start(z) != WASMOS_ERR_NONE) {
        return z->error;
    }
    uint8_t* out = buf;
    uint32_t want = (uint32_t)size;
    uint32_t produced = 0u;
    while (produced < want) {
        if (z->buf_pos == z->buf_len && !z->input_done) {
            int64_t take = LC_ZIP_CODEC_BUFFER;
            if (z->max_total_in > 0 && take > z->max_total_in - z->total_read) {
                take = z->max_total_in - z->total_read;
            }
            int32_t n = take > 0 ? mz_stream_read(z->stream.base, z->buffer, (int32_t)take) : 0;
            if (n < 0) {
                return z->error = n;
            }
            if (n == 0) {
                z->input_done = 1u;
            }
            z->buf_pos = 0u;
            z->buf_len = (uint32_t)n;
            z->total_read += n;
        }
        uint32_t mode = z->input_done && z->buf_pos == z->buf_len ? WASMOS_COMPRESS_FINISH
                                                                  : WASMOS_COMPRESS_RUN;
        uint32_t c = 0u, p = 0u;
        int32_t rc = wasmos_compress_step(z->codec,
                                          z->buffer + z->buf_pos,
                                          z->buf_len - z->buf_pos,
                                          &c,
                                          out + produced,
                                          want - produced,
                                          &p,
                                          mode);
        z->buf_pos += c;
        produced += p;
        z->total_out += p;
        if (rc == WASMOS_COMPRESS_END) {
            z->ended = 1u;
            break;
        }
        if (rc != WASMOS_ERR_NONE) {
            return lc_zip_codec_fail(z, rc);
        }
        if (c == 0u && p == 0u && mode == WASMOS_COMPRESS_FINISH) {
            /* A FINISH step with room that moves nothing has nothing left to
             * decode from; the decoder answers TRUNCATED for that itself. */
            return z->error = WASMOS_ERR_COMPRESS_FAILED;
        }
    }
    return (int32_t)produced;
}

/* Writes the buffered output to the base stream. */
static int32_t lc_zip_codec_flush(lc_zip_codec_t* z) {
    if (z->buf_len == 0u) {
        return MZ_OK;
    }
    int32_t n = mz_stream_write(z->stream.base, z->buffer, (int32_t)z->buf_len);
    if (n != (int32_t)z->buf_len) {
        return z->error = n < 0 ? n : MZ_WRITE_ERROR;
    }
    z->total_out += n;
    z->buf_len = 0u;
    return MZ_OK;
}

/* Encodes `size` bytes at `buf` (none, to finish) into the buffer, writing
 * it to the base each time it fills. */
static int32_t lc_zip_codec_encode(lc_zip_codec_t* z, const uint8_t* buf, uint32_t size,
                                   uint32_t mode) {
    uint32_t in = 0u;
    for (;;) {
        if (z->buf_len == LC_ZIP_CODEC_BUFFER && lc_zip_codec_flush(z) != MZ_OK) {
            return z->error;
        }
        uint32_t c = 0u, p = 0u;
        int32_t rc = wasmos_compress_step(z->codec,
                                          buf + in,
                                          size - in,
                                          &c,
                                          z->buffer + z->buf_len,
                                          LC_ZIP_CODEC_BUFFER - z->buf_len,
                                          &p,
                                          mode);
        in += c;
        z->buf_len += p;
        if (rc == WASMOS_COMPRESS_END) {
            return MZ_OK;
        }
        if (rc != WASMOS_ERR_NONE) {
            return lc_zip_codec_fail(z, rc);
        }
        if (mode == WASMOS_COMPRESS_RUN && in == size) {
            return MZ_OK;
        }
        if (c == 0u && p == 0u && z->buf_len < LC_ZIP_CODEC_BUFFER) {
            return z->error = WASMOS_ERR_COMPRESS_FAILED;
        }
    }
}

static int32_t lc_zip_codec_write(void* stream, const void* buf, int32_t size) {
    lc_zip_codec_t* z = stream;
    if (z->error != MZ_OK) {
        return z->error;
    }
    if (z->mode != MZ_OPEN_MODE_WRITE || size < 0 || (buf == NULL && size != 0)) {
        return MZ_PARAM_ERROR;
    }
    if (z->codec == NULL && lc_zip_codec_start(z) != WASMOS_ERR_NONE) {
        return z->error;
    }
    if (size == 0) {
        return 0;
    }
    if (lc_zip_codec_encode(z, buf, (uint32_t)size, WASMOS_COMPRESS_RUN) != MZ_OK) {
        return z->error;
    }
    z->total_in += size;
    return size;
}

static int64_t lc_zip_codec_tell(void* stream) {
    (void)stream;
    return MZ_TELL_ERROR;
}

static int32_t lc_zip_codec_seek(void* stream, int64_t offset, int32_t origin) {
    (void)stream;
    (void)offset;
    (void)origin;
    return MZ_SEEK_ERROR;
}

/* Closes the stream; writing, it finishes the encoder's stream first and
 * writes it all to the base. A second close answers what the first did.
 * The counters stay readable after (mz_zip_entry_write_close reads them). */
static int32_t lc_zip_codec_close(void* stream) {
    lc_zip_codec_t* z = stream;
    if (z->mode == 0) {
        return z->error;
    }
    if (z->mode == MZ_OPEN_MODE_WRITE && z->error == MZ_OK) {
        if (z->codec != NULL || lc_zip_codec_start(z) == WASMOS_ERR_NONE) {
            if (lc_zip_codec_encode(z, NULL, 0u, WASMOS_COMPRESS_FINISH) == MZ_OK) {
                (void)lc_zip_codec_flush(z);
            }
        }
    }
    wasmos_compress_free(z->codec);
    z->codec = NULL;
    free(z->buffer);
    z->buffer = NULL;
    z->mode = 0;
    return z->error;
}

static int32_t lc_zip_codec_error(void* stream) {
    lc_zip_codec_t* z = stream;
    return z->error;
}

static void lc_zip_codec_destroy(void** stream) {
    if (stream == NULL || *stream == NULL) {
        return;
    }
    lc_zip_codec_t* z = *stream;
    wasmos_compress_free(z->codec);
    free(z->buffer);
    free(z);
    *stream = NULL;
}

static int32_t lc_zip_codec_get_prop(void* stream, int32_t prop, int64_t* value) {
    lc_zip_codec_t* z = stream;
    switch (prop) {
    case MZ_STREAM_PROP_TOTAL_IN:
        /* Reading, the input the decoder consumed -- mz_zip_entry_read_close
         * compares it with the entry's compressed size -- not the input
         * buffered ahead of it. */
        *value = z->writing ? z->total_in : z->total_read - (int64_t)(z->buf_len - z->buf_pos);
        return MZ_OK;
    case MZ_STREAM_PROP_TOTAL_IN_MAX:
        *value = z->max_total_in;
        return MZ_OK;
    case MZ_STREAM_PROP_TOTAL_OUT:
        *value = z->total_out;
        return MZ_OK;
    case MZ_STREAM_PROP_HEADER_SIZE:
    case MZ_STREAM_PROP_FOOTER_SIZE:
        *value = 0;
        return MZ_OK;
    default:
        return MZ_EXIST_ERROR;
    }
}

static int32_t lc_zip_codec_set_prop(void* stream, int32_t prop, int64_t value) {
    lc_zip_codec_t* z = stream;
    switch (prop) {
    case MZ_STREAM_PROP_COMPRESS_LEVEL:
        z->level =
            value == MZ_COMPRESS_LEVEL_DEFAULT ? WASMOS_COMPRESS_LEVEL_DEFAULT : (int32_t)value;
        return MZ_OK;
    case MZ_STREAM_PROP_COMPRESS_METHOD:
        if (z->method == LC_METHOD_ZIP_LZMA || z->method == WASMOS_COMPRESS_XZ) {
            z->method = value == MZ_COMPRESS_METHOD_XZ ? WASMOS_COMPRESS_XZ : LC_METHOD_ZIP_LZMA;
        }
        return MZ_OK;
    case MZ_STREAM_PROP_TOTAL_IN_MAX:
        z->max_total_in = value;
        return MZ_OK;
    case MZ_STREAM_PROP_TOTAL_OUT_MAX:
        z->max_total_out = value;
        return MZ_OK;
    case MZ_STREAM_PROP_COMPRESS_WINDOW:
        return MZ_OK;
    case LC_ZIP_PROP_LIMIT:
        z->limit = (uint32_t)value;
        return MZ_OK;
    case LC_ZIP_PROP_KNOWN_SIZE:
        z->known_size = value;
        return MZ_OK;
    default:
        return MZ_EXIST_ERROR;
    }
}
