/* zip.c - the zip archives of wasmos/libcompress.h over minizip-ng's mz_zip.c
 * (libs/minizip-ng, vendored unmodified; scripts/buildgen/
 * minizip_sources.py): the archive's bytes reach it through a memory stream
 * or a stdio file stream of this file, an entry's data through the codec
 * streams of zip_codec.c. Every MZ_* answer is mapped to a packed code here;
 * the codec streams answer packed codes already, which mz_zip.c passes
 * through.
 *
 * Reading walks the central directory once when the archive opens and keeps
 * each entry's metadata (lc_zip_entry_t), so queries never move minizip-ng's
 * current entry; an entry's data is checked here against that metadata, not
 * against minizip-ng's own CRC test, which it skips for an entry not read to
 * its last compressed byte. */

#include "libcompress_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mz.h"
#include "mz_os.h"
#include "mz_strm.h"
#include "mz_strm_mem.h"
#include "mz_zip.h"
#include "wasmos/api.h"
#include "wasmos/libz.h"
#include "zip_internal.h"

/* The first capacity of a memory archive being written; it doubles as it
 * fills. Also the growth step of minizip-ng's central directory buffer. */
#define LC_MEM_FIRST (64u << 10)

/* The largest archive written in memory: wasmos_compress_zip_data hands out
 * a 32-bit length. A test build defines a smaller one. */
#ifndef LC_ZIP_MEM_MAX
#define LC_ZIP_MEM_MAX UINT32_MAX
#endif
/* The chunk an entry is extracted to a file in. */
#define LC_EXTRACT_CHUNK (64u << 10)
/* The largest entry name the zip format holds (a 16-bit length). */
#define LC_NAME_MAX 0xffffu

/* Unix mode bits in a zip entry's external attributes (the high 16 bits for
 * a "made by" Unix entry, APPNOTE 4.4.15), and MS-DOS's directory bit. */
#define LC_ATTR_DIR ((0040755u << 16) | 0x10u)
#define LC_ATTR_FILE (0100644u << 16)

/* ---- the memory stream ----------------------------------------------------
 * An archive's bytes in memory: the caller's, read in place, or the
 * library's, grown as minizip-ng writes (it also seeks back to rewrite a
 * local header once the entry's sizes are known). */

typedef struct {
    mz_stream stream;
    const uint8_t* data; /* the bytes read or written */
    uint8_t* owned;      /* writing: the buffer `data` points at */
    uint64_t size;       /* the bytes in the archive */
    uint64_t cap;        /* writing: the buffer's size */
    uint64_t pos;        /* the stream's position, at most `size` */
    uint8_t full;        /* writing: 1 once a write would pass LC_ZIP_MEM_MAX */
} lc_mem_t;

static int32_t lc_mem_open(void* stream, const char* path, int32_t mode) {
    (void)stream;
    (void)path;
    (void)mode;
    return MZ_OK;
}

static int32_t lc_mem_is_open(void* stream) {
    (void)stream;
    return MZ_OK;
}

static int32_t lc_mem_read(void* stream, void* buf, int32_t size) {
    lc_mem_t* m = stream;
    if (size <= 0) {
        return 0;
    }
    uint64_t n = m->size - m->pos;
    if (n > (uint64_t)size) {
        n = (uint64_t)size;
    }
    if (n != 0u) {
        memcpy(buf, m->data + m->pos, (size_t)n);
    }
    m->pos += n;
    return (int32_t)n;
}

static int32_t lc_mem_write(void* stream, const void* buf, int32_t size) {
    lc_mem_t* m = stream;
    if (size <= 0) {
        return 0;
    }
    uint64_t end = m->pos + (uint64_t)size;
    if (end > LC_ZIP_MEM_MAX) {
        /* lc_zip_error answers WASMOS_ERR_COMPRESS_TOO_LARGE for it. */
        m->full = 1u;
        return MZ_WRITE_ERROR;
    }
    if (end > m->cap) {
        uint64_t cap = m->cap != 0u ? m->cap : LC_MEM_FIRST;
        while (cap < end) {
            cap *= 2u;
        }
        if (cap > LC_ZIP_MEM_MAX) {
            cap = LC_ZIP_MEM_MAX;
        }
        uint8_t* grown = realloc(m->owned, (size_t)cap);
        if (grown == NULL) {
            return MZ_MEM_ERROR;
        }
        m->owned = grown;
        m->data = grown;
        m->cap = cap;
    }
    if (size != 0) {
        memcpy(m->owned + m->pos, buf, (size_t)size);
    }
    m->pos = end;
    if (end > m->size) {
        m->size = end;
    }
    return size;
}

static int64_t lc_mem_tell(void* stream) {
    lc_mem_t* m = stream;
    return (int64_t)m->pos;
}

static int32_t lc_mem_seek(void* stream, int64_t offset, int32_t origin) {
    lc_mem_t* m = stream;
    int64_t base = origin == MZ_SEEK_SET   ? 0
                   : origin == MZ_SEEK_CUR ? (int64_t)m->pos
                   : origin == MZ_SEEK_END ? (int64_t)m->size
                                           : -1;
    if (base < 0 || (offset < 0 && -offset > base) ||
        (offset > 0 && (uint64_t)offset > m->size - (uint64_t)base)) {
        return MZ_SEEK_ERROR;
    }
    m->pos = (uint64_t)(base + offset);
    return MZ_OK;
}

static int32_t lc_mem_close(void* stream) {
    (void)stream;
    return MZ_OK;
}

static int32_t lc_mem_error(void* stream) {
    (void)stream;
    return MZ_OK;
}

static void* lc_mem_create(void) {
    return NULL;
}

static void lc_mem_destroy(void** stream) {
    if (stream == NULL || *stream == NULL) {
        return;
    }
    lc_mem_t* m = *stream;
    free(m->owned);
    free(m);
    *stream = NULL;
}

static mz_stream_vtbl g_lc_mem_vtbl = {
    lc_mem_open,
    lc_mem_is_open,
    lc_mem_read,
    lc_mem_write,
    lc_mem_tell,
    lc_mem_seek,
    lc_mem_close,
    lc_mem_error,
    lc_mem_create,
    lc_mem_destroy,
    NULL,
    NULL,
};

static lc_mem_t* lc_mem_new(const uint8_t* data, uint32_t len) {
    lc_mem_t* m = calloc(1u, sizeof(*m));
    if (m != NULL) {
        m->stream.vtbl = &g_lc_mem_vtbl;
        m->data = data;
        m->size = len;
    }
    return m;
}

/* ---- the file stream ------------------------------------------------------
 * An archive file read through stdio. */

typedef struct {
    mz_stream stream;
    FILE* file;
} lc_file_t;

static int32_t lc_file_open(void* stream, const char* path, int32_t mode) {
    (void)stream;
    (void)path;
    (void)mode;
    return MZ_OK;
}

static int32_t lc_file_is_open(void* stream) {
    lc_file_t* f = stream;
    return f->file != NULL ? MZ_OK : MZ_OPEN_ERROR;
}

static int32_t lc_file_read(void* stream, void* buf, int32_t size) {
    lc_file_t* f = stream;
    if (size <= 0) {
        return 0;
    }
    size_t n = fread(buf, 1u, (size_t)size, f->file);
    if (n < (size_t)size && ferror(f->file)) {
        return MZ_READ_ERROR;
    }
    return (int32_t)n;
}

static int32_t lc_file_write(void* stream, const void* buf, int32_t size) {
    (void)stream;
    (void)buf;
    (void)size;
    return MZ_WRITE_ERROR;
}

static int64_t lc_file_tell(void* stream) {
    lc_file_t* f = stream;
    long pos = ftell(f->file);
    return pos < 0 ? MZ_TELL_ERROR : (int64_t)pos;
}

static int32_t lc_file_seek(void* stream, int64_t offset, int32_t origin) {
    lc_file_t* f = stream;
    int whence = origin == MZ_SEEK_SET ? SEEK_SET : origin == MZ_SEEK_CUR ? SEEK_CUR : SEEK_END;
    if (offset != (int64_t)(long)offset) {
        return MZ_SEEK_ERROR;
    }
    return fseek(f->file, (long)offset, whence) == 0 ? MZ_OK : MZ_SEEK_ERROR;
}

static int32_t lc_file_close(void* stream) {
    (void)stream;
    return MZ_OK;
}

static int32_t lc_file_error(void* stream) {
    (void)stream;
    return MZ_OK;
}

static void* lc_file_create(void) {
    return NULL;
}

static void lc_file_destroy(void** stream) {
    if (stream == NULL || *stream == NULL) {
        return;
    }
    lc_file_t* f = *stream;
    if (f->file != NULL) {
        fclose(f->file);
    }
    free(f);
    *stream = NULL;
}

static mz_stream_vtbl g_lc_file_vtbl = {
    lc_file_open,
    lc_file_is_open,
    lc_file_read,
    lc_file_write,
    lc_file_tell,
    lc_file_seek,
    lc_file_close,
    lc_file_error,
    lc_file_create,
    lc_file_destroy,
    NULL,
    NULL,
};

/* ---- archives ------------------------------------------------------------ */

typedef struct {
    int64_t cd_pos;    /* its central directory record's offset */
    uint64_t size;     /* declared uncompressed size */
    uint64_t csize;    /* declared compressed size */
    int64_t mtime;     /* seconds since 1970-01-01 UTC */
    uint32_t crc;      /* declared CRC-32 */
    uint32_t name_off; /* its name in the archive's name buffer */
    uint32_t name_len; /* its name's length, without the NUL kept after it */
    uint32_t method;   /* zip method */
    uint32_t flags;    /* WASMOS_COMPRESS_ZIP_* */
    uint16_t gp_flag;  /* general purpose bit flag (APPNOTE 4.4.4) */
} lc_zip_entry_t;

struct wasmos_compress_zip {
    void* mz;          /* minizip-ng's archive */
    mz_stream* stream; /* the archive's bytes: an lc_mem_t or lc_file_t */
    uint8_t writing;   /* 1 for an archive being written */
    uint8_t in_memory; /* 1 when the bytes are in memory */
    uint8_t finished;  /* writing: 1 once wasmos_compress_zip_finish ran */
    uint8_t mz_closed; /* 1 once mz_zip_close ran */
    int32_t sticky;    /* writing: the failure that spent the archive, else 0 */
    uint32_t limit;    /* reading: every entry's memory limit */
    char* path;        /* writing to a path: where, NUL-terminated */
    lc_zip_entry_t* entries;
    uint32_t count;
    uint32_t entries_cap;
    char* names; /* every entry's name, each followed by a NUL */
    uint32_t names_len;
    uint32_t names_cap;
    /* The open entry (wasmos_compress_zip_entry_open). */
    uint8_t entry_open;
    uint32_t entry_index;
    uint64_t entry_produced; /* bytes it yielded so far */
    uint32_t entry_crc;      /* the CRC-32 of those bytes */
    int32_t entry_sticky;    /* WASMOS_COMPRESS_END or the failure it answered, else 0 */
};

/* The packed code of an mz_zip.c answer: the codec streams' packed codes,
 * which it passes through, as they are. On a memory archive a seek or read
 * that fails can only be one outside the bytes, which the archive's
 * structure asked for. A writing archive, assembled in memory whether it
 * goes to a path or not, whose bytes would pass LC_ZIP_MEM_MAX answers
 * WASMOS_ERR_COMPRESS_TOO_LARGE, whatever mz_zip.c made of the refused
 * write. */
static int32_t lc_zip_error(const wasmos_compress_zip_t* z, int32_t rc) {
    if (rc >= 0) {
        return WASMOS_ERR_NONE;
    }
    if (z->writing && ((const lc_mem_t*)z->stream)->full) {
        return WASMOS_ERR_COMPRESS_TOO_LARGE;
    }
    if (rc < -0xffff) {
        return rc;
    }
    switch (rc) {
    case MZ_MEM_ERROR:
    case MZ_BUF_ERROR:
        return WASMOS_NOMEM;
    case MZ_FORMAT_ERROR:
    case MZ_END_OF_STREAM:
    case MZ_END_OF_LIST:
        return WASMOS_ERR_COMPRESS_FORMAT;
    case MZ_CRC_ERROR:
        return WASMOS_ERR_COMPRESS_CRC;
    case MZ_SUPPORT_ERROR:
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    case MZ_PASSWORD_ERROR:
    case MZ_CRYPT_ERROR:
        return WASMOS_ERR_COMPRESS_ENCRYPTED;
    case MZ_DATA_ERROR:
        return WASMOS_ERR_COMPRESS_DATA;
    case MZ_EXIST_ERROR:
        return WASMOS_ERR_COMPRESS_NOT_FOUND;
    case MZ_OPEN_ERROR:
    case MZ_CLOSE_ERROR:
    case MZ_SEEK_ERROR:
    case MZ_TELL_ERROR:
    case MZ_READ_ERROR:
    case MZ_WRITE_ERROR:
        return z->in_memory && !z->writing ? WASMOS_ERR_COMPRESS_FORMAT : WASMOS_ERR_COMPRESS_IO;
    default:
        return WASMOS_ERR_COMPRESS_FAILED;
    }
}

/* 1 when this build decodes and encodes zip method `method`. */
static int lc_zip_method_carried(uint32_t method) {
    switch (method) {
    case WASMOS_COMPRESS_ZIP_STORE:
    case WASMOS_COMPRESS_ZIP_DEFLATE:
        return 1;
    case WASMOS_COMPRESS_ZIP_BZIP2:
        return lc_method_carried(WASMOS_COMPRESS_BZIP2);
    case WASMOS_COMPRESS_ZIP_LZMA:
    case WASMOS_COMPRESS_ZIP_XZ:
        return lc_method_carried(WASMOS_COMPRESS_XZ);
    case WASMOS_COMPRESS_ZIP_ZSTD:
        return lc_method_carried(WASMOS_COMPRESS_ZSTD);
    default:
        return 0;
    }
}

/* A NUL-terminated copy of the `len` bytes at `s`, or NULL. */
static char* lc_strndup(const char* s, uint32_t len) {
    char* out = malloc((size_t)len + 1u);
    if (out != NULL) {
        if (len != 0u) {
            memcpy(out, s, len);
        }
        out[len] = '\0';
    }
    return out;
}

/* Records minizip-ng's current entry. */
static int32_t lc_zip_record(wasmos_compress_zip_t* z) {
    mz_zip_file* fi = NULL;
    if (mz_zip_entry_get_info(z->mz, &fi) != MZ_OK || fi == NULL || fi->filename == NULL) {
        return WASMOS_ERR_COMPRESS_FORMAT;
    }
    if (z->count == UINT32_MAX) {
        return WASMOS_ERR_COMPRESS_FORMAT;
    }
    if (z->count == z->entries_cap) {
        uint32_t cap = z->entries_cap != 0u ? z->entries_cap * 2u : 16u;
        lc_zip_entry_t* grown = realloc(z->entries, (size_t)cap * sizeof(*grown));
        if (grown == NULL) {
            return WASMOS_NOMEM;
        }
        z->entries = grown;
        z->entries_cap = cap;
    }
    /* A name holding a NUL ends there, for listing and extraction alike. */
    uint32_t name_len = (uint32_t)strlen(fi->filename);
    if (z->names_cap - z->names_len < name_len + 1u) {
        uint64_t cap = z->names_cap != 0u ? z->names_cap : 1024u;
        while (cap - z->names_len < (uint64_t)name_len + 1u) {
            cap *= 2u;
        }
        if (cap > UINT32_MAX) {
            return WASMOS_NOMEM;
        }
        char* grown = realloc(z->names, (size_t)cap);
        if (grown == NULL) {
            return WASMOS_NOMEM;
        }
        z->names = grown;
        z->names_cap = (uint32_t)cap;
    }
    lc_zip_entry_t* e = &z->entries[z->count];
    e->cd_pos = mz_zip_get_entry(z->mz);
    e->size = fi->uncompressed_size < 0 ? 0u : (uint64_t)fi->uncompressed_size;
    e->csize = fi->compressed_size < 0 ? 0u : (uint64_t)fi->compressed_size;
    e->mtime = (int64_t)fi->modified_date;
    e->crc = fi->crc;
    e->name_off = z->names_len;
    e->name_len = name_len;
    e->method = fi->compression_method;
    e->flags = 0u;
    e->gp_flag = fi->flag;
    if (mz_zip_entry_is_dir(z->mz) == MZ_OK) {
        e->flags |= WASMOS_COMPRESS_ZIP_DIR;
    }
    if (mz_zip_entry_is_symlink(z->mz) == MZ_OK) {
        e->flags |= WASMOS_COMPRESS_ZIP_SYMLINK;
    }
    if ((fi->flag & MZ_ZIP_FLAG_ENCRYPTED) != 0u || fi->aes_version != 0u ||
        fi->compression_method == MZ_COMPRESS_METHOD_AES) {
        e->flags |= WASMOS_COMPRESS_ZIP_ENCRYPTED;
    }
    memcpy(z->names + z->names_len, fi->filename, name_len + 1u);
    z->names_len += name_len + 1u;
    z->count++;
    return WASMOS_ERR_NONE;
}

/* Opens `stream` as an archive for reading; frees it on failure. */
static int32_t lc_zip_open_stream(mz_stream* stream, uint8_t in_memory,
                                  wasmos_compress_zip_t** out) {
    wasmos_compress_zip_t* z = calloc(1u, sizeof(*z));
    if (z == NULL) {
        mz_stream_delete((void**)&stream);
        return WASMOS_NOMEM;
    }
    z->stream = stream;
    z->in_memory = in_memory;
    z->limit = WASMOS_COMPRESS_LIMIT_DEFAULT;
    z->mz = mz_zip_create();
    if (z->mz == NULL) {
        wasmos_compress_zip_free(z);
        return WASMOS_NOMEM;
    }
    int32_t rc = mz_zip_open(z->mz, stream, MZ_OPEN_MODE_READ);
    if (rc != MZ_OK) {
        /* mz_zip_open closed the archive itself. Its EXIST is the end of
         * central directory record it did not find. */
        z->mz_closed = 1u;
        rc = rc == MZ_EXIST_ERROR ? WASMOS_ERR_COMPRESS_FORMAT : lc_zip_error(z, rc);
        wasmos_compress_zip_free(z);
        return rc;
    }
    int32_t err = mz_zip_goto_first_entry(z->mz);
    while (err == MZ_OK) {
        rc = lc_zip_record(z);
        if (rc != WASMOS_ERR_NONE) {
            wasmos_compress_zip_free(z);
            return rc;
        }
        err = mz_zip_goto_next_entry(z->mz);
    }
    uint64_t declared = 0u;
    if (err != MZ_END_OF_LIST) {
        rc = lc_zip_error(z, err);
    } else if (mz_zip_get_number_entry(z->mz, &declared) != MZ_OK || declared != z->count) {
        /* A central directory that ends before the entries it counts. */
        rc = WASMOS_ERR_COMPRESS_FORMAT;
    }
    if (rc != WASMOS_ERR_NONE) {
        wasmos_compress_zip_free(z);
        return rc;
    }
    *out = z;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_open(const uint8_t* data, uint32_t len, wasmos_compress_zip_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (data == NULL && len != 0u) {
        return WASMOS_INVAL;
    }
    lc_mem_t* m = lc_mem_new(data, len);
    if (m == NULL) {
        return WASMOS_NOMEM;
    }
    return lc_zip_open_stream(&m->stream, 1u, out);
}

int32_t wasmos_compress_zip_open_path(const char* path, uint32_t path_len,
                                      wasmos_compress_zip_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (path == NULL || path_len == 0u) {
        return WASMOS_INVAL;
    }
    char* p = lc_strndup(path, path_len);
    lc_file_t* f = calloc(1u, sizeof(*f));
    if (p == NULL || f == NULL) {
        free(p);
        free(f);
        return WASMOS_NOMEM;
    }
    f->stream.vtbl = &g_lc_file_vtbl;
    f->file = fopen(p, "rb");
    free(p);
    if (f->file == NULL) {
        free(f);
        return WASMOS_ERR_COMPRESS_IO;
    }
    return lc_zip_open_stream(&f->stream, 0u, out);
}

static int32_t lc_zip_create(const char* path, uint32_t path_len, wasmos_compress_zip_t** out) {
    wasmos_compress_zip_t* z = calloc(1u, sizeof(*z));
    lc_mem_t* m = lc_mem_new(NULL, 0u);
    if (z == NULL || m == NULL) {
        free(z);
        free(m);
        return WASMOS_NOMEM;
    }
    z->stream = &m->stream;
    z->writing = 1u;
    z->in_memory = 1u;
    if (path != NULL) {
        z->path = lc_strndup(path, path_len);
        if (z->path == NULL) {
            wasmos_compress_zip_free(z);
            return WASMOS_NOMEM;
        }
    }
    z->mz = mz_zip_create();
    if (z->mz == NULL) {
        wasmos_compress_zip_free(z);
        return WASMOS_NOMEM;
    }
    /* The bytes are seekable: each local header gets its sizes once they
     * are known, in place of a data descriptor after the data. */
    mz_zip_set_data_descriptor(z->mz, 0u);
    int32_t rc = mz_zip_open(z->mz, z->stream, MZ_OPEN_MODE_WRITE);
    if (rc != MZ_OK) {
        z->mz_closed = 1u;
        rc = lc_zip_error(z, rc);
        wasmos_compress_zip_free(z);
        return rc;
    }
    void* cd = NULL;
    if (mz_zip_get_cd_mem_stream(z->mz, &cd) == MZ_OK && cd != NULL) {
        mz_stream_mem_set_grow_size(cd, (int32_t)LC_MEM_FIRST);
    }
    *out = z;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_create(wasmos_compress_zip_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    return lc_zip_create(NULL, 0u, out);
}

int32_t wasmos_compress_zip_create_path(const char* path, uint32_t path_len,
                                        wasmos_compress_zip_t** out) {
    if (out == NULL) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (path == NULL || path_len == 0u) {
        return WASMOS_INVAL;
    }
    return lc_zip_create(path, path_len, out);
}

int32_t wasmos_compress_zip_set_limit(wasmos_compress_zip_t* zip, uint32_t limit) {
    if (zip == NULL || zip->writing || zip->entry_open || limit < WASMOS_COMPRESS_LIMIT_MIN) {
        return WASMOS_INVAL;
    }
    zip->limit = limit;
    return WASMOS_ERR_NONE;
}

void wasmos_compress_zip_free(wasmos_compress_zip_t* zip) {
    if (zip == NULL) {
        return;
    }
    if (zip->mz != NULL) {
        if (!zip->mz_closed) {
            mz_zip_close(zip->mz);
        }
        mz_zip_delete(&zip->mz);
    }
    mz_stream_delete((void**)&zip->stream);
    free(zip->path);
    free(zip->entries);
    free(zip->names);
    free(zip);
}

int32_t wasmos_compress_zip_count(const wasmos_compress_zip_t* zip, uint32_t* out) {
    if (zip == NULL || out == NULL || zip->writing) {
        return WASMOS_INVAL;
    }
    *out = zip->count;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_find(const wasmos_compress_zip_t* zip, const char* name, uint32_t len,
                                 uint32_t* index) {
    if (zip == NULL || index == NULL || (name == NULL && len != 0u) || zip->writing) {
        return WASMOS_INVAL;
    }
    for (uint32_t i = 0; i < zip->count; ++i) {
        const lc_zip_entry_t* e = &zip->entries[i];
        if (e->name_len == len && memcmp(zip->names + e->name_off, name, len) == 0) {
            *index = i;
            return WASMOS_ERR_NONE;
        }
    }
    return WASMOS_ERR_COMPRESS_NOT_FOUND;
}

/* Entry `index` of a reading archive, or NULL. */
static const lc_zip_entry_t* lc_zip_entry(const wasmos_compress_zip_t* zip, uint32_t index) {
    if (zip == NULL || zip->writing || index >= zip->count) {
        return NULL;
    }
    return &zip->entries[index];
}

int32_t wasmos_compress_zip_name(const wasmos_compress_zip_t* zip, uint32_t index, char* out,
                                 uint32_t cap, uint32_t* out_len) {
    const lc_zip_entry_t* e = lc_zip_entry(zip, index);
    if (e == NULL || out_len == NULL || (out == NULL && cap != 0u)) {
        return WASMOS_INVAL;
    }
    *out_len = e->name_len;
    if (cap < e->name_len) {
        return WASMOS_ERR_COMPRESS_NO_SPACE;
    }
    if (e->name_len != 0u) {
        memcpy(out, zip->names + e->name_off, e->name_len);
    }
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_stat(const wasmos_compress_zip_t* zip, uint32_t index, uint64_t* size,
                                 uint64_t* compressed_size, uint32_t* method, uint32_t* crc32,
                                 int64_t* mtime, uint32_t* flags) {
    const lc_zip_entry_t* e = lc_zip_entry(zip, index);
    if (e == NULL) {
        return WASMOS_INVAL;
    }
    if (size != NULL) {
        *size = e->size;
    }
    if (compressed_size != NULL) {
        *compressed_size = e->csize;
    }
    if (method != NULL) {
        *method = e->method;
    }
    if (crc32 != NULL) {
        *crc32 = e->crc;
    }
    if (mtime != NULL) {
        *mtime = e->mtime;
    }
    if (flags != NULL) {
        *flags = e->flags;
    }
    return WASMOS_ERR_NONE;
}

/* Why entry `e` cannot be decoded, before anything is read: encrypted, or
 * of a method this build does not carry. */
static int32_t lc_zip_decodable(const lc_zip_entry_t* e) {
    if ((e->flags & WASMOS_COMPRESS_ZIP_ENCRYPTED) != 0u) {
        return WASMOS_ERR_COMPRESS_ENCRYPTED;
    }
    if (!lc_zip_method_carried(e->method)) {
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
    return WASMOS_ERR_NONE;
}

void wasmos_compress_zip_entry_close(wasmos_compress_zip_t* zip) {
    if (zip == NULL || !zip->entry_open) {
        return;
    }
    /* Its answer is minizip-ng's own CRC test, which entry_read made. */
    (void)mz_zip_entry_close(zip->mz);
    zip->entry_open = 0u;
}

int32_t wasmos_compress_zip_entry_open(wasmos_compress_zip_t* zip, uint32_t index) {
    const lc_zip_entry_t* e = lc_zip_entry(zip, index);
    if (e == NULL) {
        return WASMOS_INVAL;
    }
    wasmos_compress_zip_entry_close(zip);
    int32_t rc = lc_zip_decodable(e);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    int32_t err = mz_zip_goto_entry(zip->mz, e->cd_pos);
    if (err == MZ_OK) {
        err = mz_zip_entry_read_open(zip->mz, 0u, NULL);
    }
    if (err != MZ_OK) {
        return lc_zip_error(zip, err);
    }
    if (e->method != WASMOS_COMPRESS_ZIP_STORE) {
        /* The codec stream (zip_codec.c) reads no input past the entry's
         * compressed bytes and decodes within the archive's limit. A zip
         * method 14 entry without an end marker ends at its size alone; one
         * with the marker decodes to it, so data past the declared size is
         * OVERSIZE here, not the decoder's DATA. */
        void* cs = NULL;
        if (mz_zip_entry_get_compress_stream(zip->mz, &cs) != MZ_OK || cs == NULL) {
            (void)mz_zip_entry_close(zip->mz);
            return WASMOS_ERR_COMPRESS_FAILED;
        }
        mz_stream_set_prop_int64(cs, MZ_STREAM_PROP_TOTAL_IN_MAX, (int64_t)e->csize);
        mz_stream_set_prop_int64(cs, MZ_STREAM_PROP_TOTAL_OUT_MAX, (int64_t)e->size);
        mz_stream_set_prop_int64(cs, LC_ZIP_PROP_LIMIT, (int64_t)zip->limit);
        if (e->method == WASMOS_COMPRESS_ZIP_LZMA &&
            (e->gp_flag & MZ_ZIP_FLAG_LZMA_EOS_MARKER) == 0u) {
            mz_stream_set_prop_int64(cs, LC_ZIP_PROP_KNOWN_SIZE, (int64_t)e->size);
        }
    }
    zip->entry_open = 1u;
    zip->entry_index = index;
    zip->entry_produced = 0u;
    zip->entry_crc = 0u;
    zip->entry_sticky = 0;
    return WASMOS_ERR_NONE;
}

/* After the open entry yielded its declared size: one more byte would be
 * OVERSIZE, the end of its data must come, and its CRC-32 must match. */
static int32_t lc_zip_entry_end(wasmos_compress_zip_t* zip, const lc_zip_entry_t* e) {
    uint8_t probe = 0u;
    int32_t r = mz_zip_entry_read(zip->mz, &probe, 1);
    if (r < 0) {
        return lc_zip_error(zip, r);
    }
    if (r > 0) {
        return WASMOS_ERR_COMPRESS_OVERSIZE;
    }
    return zip->entry_crc == e->crc ? WASMOS_COMPRESS_END : WASMOS_ERR_COMPRESS_CRC;
}

int32_t wasmos_compress_zip_entry_read(wasmos_compress_zip_t* zip, uint8_t* dst, uint32_t cap,
                                       uint32_t* produced) {
    if (produced != NULL) {
        *produced = 0u;
    }
    if (zip == NULL || produced == NULL || (dst == NULL && cap != 0u) || !zip->entry_open) {
        return WASMOS_INVAL;
    }
    if (zip->entry_sticky != 0) {
        return zip->entry_sticky;
    }
    const lc_zip_entry_t* e = &zip->entries[zip->entry_index];
    int32_t rc = WASMOS_ERR_NONE;
    uint64_t left = e->size - zip->entry_produced;
    if (left != 0u && cap != 0u) {
        /* Never more than the entry declares, nor than mz_zip_entry_read
         * takes in one call. */
        uint64_t want = left < cap ? left : cap;
        if (want > INT32_MAX) {
            want = INT32_MAX;
        }
        int32_t r = mz_zip_entry_read(zip->mz, dst, (int32_t)want);
        if (r < 0) {
            rc = lc_zip_error(zip, r);
        } else if (r == 0) {
            rc = WASMOS_ERR_COMPRESS_SIZE_MISMATCH;
        } else {
            zip->entry_crc = wasmos_z_crc32(zip->entry_crc, dst, (uint32_t)r);
            zip->entry_produced += (uint32_t)r;
            *produced = (uint32_t)r;
            left -= (uint32_t)r;
        }
    }
    if (rc == WASMOS_ERR_NONE && left == 0u) {
        rc = lc_zip_entry_end(zip, e);
    }
    if (rc != WASMOS_ERR_NONE) {
        zip->entry_sticky = rc;
    }
    return rc;
}

/* Decodes the open entry into `dst`, which holds its declared size. */
static int32_t lc_zip_entry_drain(wasmos_compress_zip_t* zip, uint8_t* dst, uint32_t size) {
    uint32_t done = 0u;
    for (;;) {
        uint32_t n = 0u;
        int32_t rc = wasmos_compress_zip_entry_read(zip, dst + done, size - done, &n);
        done += n;
        if (rc == WASMOS_COMPRESS_END) {
            return WASMOS_ERR_NONE;
        }
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
    }
}

int32_t wasmos_compress_zip_read(wasmos_compress_zip_t* zip, uint32_t index, uint8_t* dst,
                                 uint32_t cap, uint32_t* out_len) {
    if (out_len == NULL) {
        return WASMOS_INVAL;
    }
    *out_len = 0u;
    const lc_zip_entry_t* e = lc_zip_entry(zip, index);
    if (e == NULL || (dst == NULL && cap != 0u) || zip->entry_open) {
        return WASMOS_INVAL;
    }
    if (e->size > cap) {
        int32_t rc = lc_zip_decodable(e);
        return rc != WASMOS_ERR_NONE ? rc : WASMOS_ERR_COMPRESS_NO_SPACE;
    }
    int32_t rc = wasmos_compress_zip_entry_open(zip, index);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    rc = lc_zip_entry_drain(zip, dst, (uint32_t)e->size);
    wasmos_compress_zip_entry_close(zip);
    if (rc == WASMOS_ERR_NONE) {
        *out_len = (uint32_t)e->size;
    }
    return rc;
}

/* ---- extraction ---------------------------------------------------------- */

/* 1 when the `len` bytes of `name` name a path inside the directory they are
 * extracted to: not empty, not absolute ('/', or a drive prefix such as
 * "C:"), no backslash (a separator to Windows-made tools), no ".."
 * component, and at least one component that is not "." or empty. */
static int lc_zip_name_safe(const char* name, uint32_t len) {
    if (len == 0u || name[0] == '/') {
        return 0;
    }
    if (len >= 2u && name[1] == ':' &&
        ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z'))) {
        return 0;
    }
    int named = 0;
    uint32_t start = 0u;
    for (uint32_t i = 0; i <= len; ++i) {
        if (i < len && name[i] == '\\') {
            return 0;
        }
        if (i < len && name[i] != '/') {
            continue;
        }
        uint32_t n = i - start;
        if (n == 2u && name[start] == '.' && name[start + 1u] == '.') {
            return 0;
        }
        if (n != 0u && !(n == 1u && name[start] == '.')) {
            named = 1;
        }
        start = i + 1u;
    }
    return named;
}

/* Makes the directory at `path` unless one is there; a symbolic link there is
 * UNSAFE_NAME, anything else IO. */
static int32_t lc_zip_make_dir(const char* path) {
    struct stat st;
    if (lstat(path, &st) == 0) {
        if ((st.st_mode & S_IFMT) == S_IFLNK) {
            return WASMOS_ERR_COMPRESS_UNSAFE_NAME;
        }
        return (st.st_mode & S_IFMT) == S_IFDIR ? WASMOS_ERR_NONE : WASMOS_ERR_COMPRESS_IO;
    }
    return mkdir(path, 0755) == 0 ? WASMOS_ERR_NONE : WASMOS_ERR_COMPRESS_IO;
}

/* Writes the open entry to a new file at `path`. */
static int32_t lc_zip_write_file(wasmos_compress_zip_t* zip, const char* path) {
    struct stat st;
    if (lstat(path, &st) == 0) {
        if ((st.st_mode & S_IFMT) == S_IFLNK) {
            return WASMOS_ERR_COMPRESS_UNSAFE_NAME;
        }
        if ((st.st_mode & S_IFMT) == S_IFDIR) {
            return WASMOS_ERR_COMPRESS_IO;
        }
    }
    uint8_t* chunk = malloc(LC_EXTRACT_CHUNK);
    if (chunk == NULL) {
        return WASMOS_NOMEM;
    }
    FILE* f = fopen(path, "wb");
    if (f == NULL) {
        free(chunk);
        return WASMOS_ERR_COMPRESS_IO;
    }
    int32_t rc;
    for (;;) {
        uint32_t n = 0u;
        rc = wasmos_compress_zip_entry_read(zip, chunk, LC_EXTRACT_CHUNK, &n);
        if (n != 0u && fwrite(chunk, 1u, n, f) != n) {
            rc = WASMOS_ERR_COMPRESS_IO;
        }
        if (rc != WASMOS_ERR_NONE) {
            break;
        }
    }
    if (fclose(f) != 0 && rc == WASMOS_COMPRESS_END) {
        rc = WASMOS_ERR_COMPRESS_IO;
    }
    free(chunk);
    if (rc != WASMOS_COMPRESS_END) {
        /* A file whose data failed a check, or was cut short, is not left
         * behind as though it were the entry. */
        (void)remove(path);
        return rc;
    }
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_extract(wasmos_compress_zip_t* zip, uint32_t index, const char* dir,
                                    uint32_t dir_len) {
    const lc_zip_entry_t* e = lc_zip_entry(zip, index);
    if (e == NULL || dir == NULL || dir_len == 0u || zip->entry_open) {
        return WASMOS_INVAL;
    }
    const char* name = zip->names + e->name_off;
    if (!lc_zip_name_safe(name, e->name_len)) {
        return WASMOS_ERR_COMPRESS_UNSAFE_NAME;
    }
    if ((e->flags & WASMOS_COMPRESS_ZIP_SYMLINK) != 0u) {
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_ENTRY;
    }
    int is_dir = (e->flags & WASMOS_COMPRESS_ZIP_DIR) != 0u;
    if (!is_dir) {
        int32_t rc = lc_zip_decodable(e);
        if (rc != WASMOS_ERR_NONE) {
            return rc;
        }
    }
    /* dir + '/' + name, NUL-terminated. */
    size_t path_len = (size_t)dir_len + 1u + e->name_len;
    char* path = malloc(path_len + 1u);
    if (path == NULL) {
        return WASMOS_NOMEM;
    }
    memcpy(path, dir, dir_len);
    path[dir_len] = '/';
    memcpy(path + dir_len + 1u, name, e->name_len);
    path[path_len] = '\0';
    while (path_len > dir_len + 1u && path[path_len - 1u] == '/') {
        path[--path_len] = '\0';
    }
    /* Every directory the name passes through, and the entry's own for a
     * directory entry; "." and empty components name the one before. */
    int32_t rc = WASMOS_ERR_NONE;
    for (size_t i = dir_len + 1u; rc == WASMOS_ERR_NONE && i <= path_len; ++i) {
        if (path[i] != '/' && path[i] != '\0') {
            continue;
        }
        if (path[i] == '\0' && !is_dir) {
            break;
        }
        size_t start = i;
        while (start > dir_len + 1u && path[start - 1u] != '/') {
            --start;
        }
        size_t n = i - start;
        if (n == 0u || (n == 1u && path[start] == '.')) {
            continue;
        }
        char saved = path[i];
        path[i] = '\0';
        rc = lc_zip_make_dir(path);
        path[i] = saved;
    }
    if (rc == WASMOS_ERR_NONE && !is_dir) {
        rc = wasmos_compress_zip_entry_open(zip, index);
        if (rc == WASMOS_ERR_NONE) {
            rc = lc_zip_write_file(zip, path);
            wasmos_compress_zip_entry_close(zip);
        }
    }
    free(path);
    return rc;
}

/* ---- writing ------------------------------------------------------------- */

/* 1 when an entry of zip method `method` takes `level` (zip_add's levels). */
static int lc_zip_level_ok(uint32_t method, int32_t level) {
    if (level == WASMOS_COMPRESS_LEVEL_DEFAULT || level == 0 ||
        method == WASMOS_COMPRESS_ZIP_STORE) {
        return 1;
    }
    switch (method) {
    case WASMOS_COMPRESS_ZIP_DEFLATE:
    case WASMOS_COMPRESS_ZIP_BZIP2:
    case WASMOS_COMPRESS_ZIP_LZMA:
    case WASMOS_COMPRESS_ZIP_XZ:
        return level >= 1 && level <= 9;
    case WASMOS_COMPRESS_ZIP_ZSTD:
        return level >= 1 && level <= 22;
    default:
        return 0;
    }
}

/* Adds one entry; any failure is the archive's sticky failure. */
static int32_t lc_zip_add(wasmos_compress_zip_t* zip, const char* name, const uint8_t* data,
                          uint32_t len, uint32_t method, int32_t level, int64_t mtime, int is_dir) {
    mz_zip_file fi;
    memset(&fi, 0, sizeof(fi));
    fi.version_madeby = (uint16_t)((MZ_HOST_SYSTEM_UNIX << 8) | MZ_VERSION_MADEBY_ZIP_VERSION);
    fi.compression_method = (uint16_t)method;
    fi.flag = MZ_ZIP_FLAG_UTF8;
    fi.modified_date = (time_t)mtime;
    fi.filename = name;
    fi.external_fa = is_dir ? LC_ATTR_DIR : LC_ATTR_FILE;
    fi.zip64 = MZ_ZIP64_AUTO;
    int16_t mz_level =
        level == WASMOS_COMPRESS_LEVEL_DEFAULT ? MZ_COMPRESS_LEVEL_DEFAULT : (int16_t)level;
    int32_t err = mz_zip_entry_write_open(zip->mz, &fi, mz_level, 0u, NULL);
    if (err != MZ_OK) {
        return lc_zip_error(zip, err);
    }
    uint32_t off = 0u;
    while (err == MZ_OK && off < len) {
        uint32_t chunk = len - off < (uint32_t)INT32_MAX ? len - off : (uint32_t)INT32_MAX;
        int32_t n = mz_zip_entry_write(zip->mz, data + off, (int32_t)chunk);
        if (n != (int32_t)chunk) {
            err = n < 0 ? n : MZ_WRITE_ERROR;
        }
        off += chunk;
    }
    /* mz_zip_entry_close ignores the codec stream's close, where an encoder
     * writes the end of its stream; it is closed first to hear its answer. */
    void* cs = NULL;
    if (err == MZ_OK && mz_zip_entry_get_compress_stream(zip->mz, &cs) == MZ_OK && cs != NULL) {
        int32_t closed = mz_stream_close(cs);
        if (closed != MZ_OK) {
            err = closed;
        }
    }
    int32_t closed = mz_zip_entry_close(zip->mz);
    if (err == MZ_OK) {
        err = closed;
    }
    return lc_zip_error(zip, err);
}

int32_t wasmos_compress_zip_add(wasmos_compress_zip_t* zip, const char* name, uint32_t name_len,
                                const uint8_t* data, uint32_t len, uint32_t method, int32_t level,
                                int64_t mtime) {
    if (zip == NULL || !zip->writing || zip->finished || name == NULL || name_len == 0u ||
        name_len > LC_NAME_MAX || (data == NULL && len != 0u)) {
        return WASMOS_INVAL;
    }
    if (zip->sticky != 0) {
        return zip->sticky;
    }
    int is_dir = name[name_len - 1u] == '/';
    if (is_dir && len != 0u) {
        return WASMOS_INVAL;
    }
    if (!lc_zip_method_carried(method)) {
        return WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD;
    }
    if (!lc_zip_level_ok(method, level) || memchr(name, '\0', name_len) != NULL) {
        return WASMOS_INVAL;
    }
    char* copy = lc_strndup(name, name_len);
    if (copy == NULL) {
        return WASMOS_NOMEM;
    }
    int32_t rc = lc_zip_add(zip, copy, data, len, method, level, mtime, is_dir);
    free(copy);
    if (rc != WASMOS_ERR_NONE) {
        zip->sticky = rc;
    }
    return rc;
}

/* Writes a finished path archive's bytes to its file. */
static int32_t lc_zip_write_path(const wasmos_compress_zip_t* zip) {
    const lc_mem_t* m = (const lc_mem_t*)zip->stream;
    FILE* f = fopen(zip->path, "wb");
    if (f == NULL) {
        return WASMOS_ERR_COMPRESS_IO;
    }
    size_t n = m->size != 0u ? fwrite(m->data, 1u, (size_t)m->size, f) : 0u;
    int closed = fclose(f);
    return n == (size_t)m->size && closed == 0 ? WASMOS_ERR_NONE : WASMOS_ERR_COMPRESS_IO;
}

int32_t wasmos_compress_zip_finish(wasmos_compress_zip_t* zip) {
    if (zip == NULL || !zip->writing || zip->finished) {
        return WASMOS_INVAL;
    }
    if (zip->sticky != 0) {
        return zip->sticky;
    }
    int32_t rc = lc_zip_error(zip, mz_zip_close(zip->mz));
    zip->mz_closed = 1u;
    if (rc == WASMOS_ERR_NONE && zip->path != NULL) {
        rc = lc_zip_write_path(zip);
    }
    if (rc != WASMOS_ERR_NONE) {
        zip->sticky = rc;
        return rc;
    }
    zip->finished = 1u;
    return WASMOS_ERR_NONE;
}

int32_t wasmos_compress_zip_data(const wasmos_compress_zip_t* zip, const uint8_t** data,
                                 uint32_t* len) {
    if (zip == NULL || data == NULL || len == NULL || !zip->writing || !zip->finished ||
        zip->path != NULL) {
        return WASMOS_INVAL;
    }
    const lc_mem_t* m = (const lc_mem_t*)zip->stream;
    *data = m->data;
    *len = (uint32_t)m->size;
    return WASMOS_ERR_NONE;
}
