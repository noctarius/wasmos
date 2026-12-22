/* stream.c - buffered FILE streams over the POSIX descriptor calls in unistd.c.
 *
 * Every read(), write() and lseek() on a file descriptor is a synchronous round
 * trip to the FS manager, so a stream keeps a buffer that turns the common
 * patterns into memory copies: a byte-at-a-time or line-at-a-time read, a seek
 * back into what was just read, a run of small writes.
 *
 * A stream is read-only or write-only (fopen has no update modes), and its
 * buffer serves that one direction:
 *
 *  - read: buf[0, len) holds the file's bytes from offset buf_off, and the
 *    caller's position is buf_off + pos. The descriptor's own offset is always
 *    buf_off + len, so a seek that lands inside [buf_off, buf_off + len] only
 *    moves `pos`;
 *  - write: buf[0, pos) holds bytes not yet written. They go out when the
 *    buffer fills, and on fflush, fseek, ftell, fclose and exit().
 *
 * The standard streams carry no buffer: they are the console (unistd.h), whose
 * reads return what was typed and whose writes must appear when made. A file
 * stream whose buffer cannot be allocated works the same way, unbuffered. */
#include "fcntl.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"
#include "stdio_internal.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define LIBC_STREAM_COUNT 8
#define LIBC_STREAM_MODE_READ 0x1
#define LIBC_STREAM_MODE_WRITE 0x2
/* One FS request reads or writes up to a transfer buffer (2 MiB), so a refill
 * costs one round trip whatever this size is; 64 KiB covers runs of
 * neighbouring records -- a WAD's lumps, a config file -- without holding much
 * memory per open stream. */
#define LIBC_STREAM_BUFFER_SIZE 65536u

static FILE g_streams[LIBC_STREAM_COUNT];
static uint8_t g_stream_used[LIBC_STREAM_COUNT];

/* The standard streams. Outside the pool, so fclose() cannot retire them. */
static FILE g_std_streams[3] = {
    {STDIN_FILENO, LIBC_STREAM_MODE_READ, 0, 0, NULL, 0, 0, 0, 0},
    {STDOUT_FILENO, LIBC_STREAM_MODE_WRITE, 0, 0, NULL, 0, 0, 0, 0},
    {STDERR_FILENO, LIBC_STREAM_MODE_WRITE, 0, 0, NULL, 0, 0, 0, 0},
};
FILE* __wasmos_stdin(void) {
    return &g_std_streams[0];
}

FILE* __wasmos_stdout(void) {
    return &g_std_streams[1];
}

FILE* __wasmos_stderr(void) {
    return &g_std_streams[2];
}

static int stream_open(const FILE* s) {
    return s && s->fd >= 0;
}

static int stream_buffered_read(const FILE* s) {
    return s->buf && (s->mode & LIBC_STREAM_MODE_READ);
}

static int stream_buffered_write(const FILE* s) {
    return s->buf && (s->mode & LIBC_STREAM_MODE_WRITE);
}

/* write() all of [data, data + count). Returns the bytes written; a shortfall
 * sets the error flag. Advances only on progress, so a backend that accepts
 * nothing ends the loop. */
static size_t stream_write_raw(FILE* s, const unsigned char* data, size_t count) {
    size_t done = 0;
    while (done < count) {
        ssize_t rc = write(s->fd, data + done, count - done);
        if (rc <= 0) {
            s->error = 1;
            break;
        }
        done += (size_t)rc;
    }
    return done;
}

/* read() until `count` bytes, end of file or an error. A read() short of the
 * request is not end of file -- a console or pipe returns what it has -- so
 * only 0 is. Returns the bytes read and sets eof or error. */
static size_t stream_read_raw(FILE* s, unsigned char* data, size_t count) {
    size_t done = 0;
    while (done < count) {
        ssize_t rc = read(s->fd, data + done, count - done);
        if (rc < 0) {
            s->error = 1;
            break;
        }
        if (rc == 0) {
            s->eof = 1;
            break;
        }
        done += (size_t)rc;
    }
    return done;
}

/* Write out a write stream's pending bytes. Returns 0, or EOF with the error
 * flag set; the pending bytes are dropped either way, so a stream whose backend
 * keeps failing does not keep a full buffer forever. */
static int stream_flush(FILE* s) {
    size_t pending;
    if (!stream_buffered_write(s) || s->pos == 0) {
        return 0;
    }
    pending = s->pos;
    s->pos = 0;
    return stream_write_raw(s, s->buf, pending) == pending ? 0 : EOF;
}

/* Replace a read stream's buffer with the next bytes of the file. Returns 0
 * with at least one byte buffered, or EOF with eof or error set. One read():
 * a short answer is buffered as it is. */
static int stream_refill(FILE* s) {
    ssize_t rc;
    s->buf_off += (long)s->len;
    s->pos = 0;
    s->len = 0;
    rc = read(s->fd, s->buf, s->buf_size);
    if (rc < 0) {
        s->error = 1;
        return EOF;
    }
    if (rc == 0) {
        s->eof = 1;
        return EOF;
    }
    s->len = (size_t)rc;
    return 0;
}

static void stream_flush_all(void) {
    for (size_t i = 0; i < LIBC_STREAM_COUNT; ++i) {
        if (g_stream_used[i]) {
            (void)stream_flush(&g_streams[i]);
        }
    }
}

FILE* fopen(const char* path, const char* mode) {
    int fd;
    int open_flags = 0;
    int stream_mode = 0;

    if (!mode) {
        return NULL;
    }
    if (strcmp(mode, "r") == 0 || strcmp(mode, "rb") == 0) {
        open_flags = O_RDONLY;
        stream_mode = LIBC_STREAM_MODE_READ;
    } else if (strcmp(mode, "w") == 0 || strcmp(mode, "wb") == 0) {
        open_flags = O_WRONLY | O_CREAT | O_TRUNC;
        stream_mode = LIBC_STREAM_MODE_WRITE;
    } else if (strcmp(mode, "a") == 0 || strcmp(mode, "ab") == 0) {
        open_flags = O_WRONLY | O_CREAT | O_APPEND;
        stream_mode = LIBC_STREAM_MODE_WRITE;
    } else {
        /* TODO: Extend stdio mode parsing for update modes such as r+/w+/a+. */
        return NULL;
    }

    for (size_t i = 0; i < LIBC_STREAM_COUNT; ++i) {
        FILE* s = &g_streams[i];
        if (g_stream_used[i]) {
            continue;
        }
        fd = open(path, open_flags, 0644);
        if (fd < 0) {
            return NULL;
        }
        g_stream_used[i] = 1;
        memset(s, 0, sizeof(*s));
        s->fd = fd;
        s->mode = stream_mode;
        s->buf = (unsigned char*)malloc(LIBC_STREAM_BUFFER_SIZE);
        s->buf_size = s->buf ? LIBC_STREAM_BUFFER_SIZE : 0;
        libc_exit_flush_hook = stream_flush_all;
        return s;
    }
    return NULL;
}

size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream) {
    unsigned char* dst = (unsigned char*)ptr;
    size_t total;
    size_t done = 0;

    if (!ptr || !stream_open(stream) || size == 0 || nmemb == 0) {
        return 0;
    }
    if ((stream->mode & LIBC_STREAM_MODE_READ) == 0 || nmemb > (size_t)-1 / size) {
        stream->error = 1;
        return 0;
    }
    total = size * nmemb;
    if (!stream->buf) {
        return stream_read_raw(stream, dst, total) / size;
    }
    while (done < total) {
        size_t avail = stream->len - stream->pos;
        if (avail > 0) {
            size_t n = total - done < avail ? total - done : avail;
            memcpy(dst + done, stream->buf + stream->pos, n);
            stream->pos += n;
            done += n;
            continue;
        }
        if (total - done >= stream->buf_size) {
            /* At least a buffer's worth left: read it straight into the
             * caller's memory; the empty buffer then starts after it. */
            size_t got;
            stream->buf_off += (long)stream->len;
            stream->pos = 0;
            stream->len = 0;
            got = stream_read_raw(stream, dst + done, total - done);
            stream->buf_off += (long)got;
            done += got;
            break;
        }
        if (stream_refill(stream) != 0) {
            break;
        }
    }
    /* Bytes past the last whole item are consumed and unreportable -- C leaves
     * a partially read element indeterminate -- so a caller that must not lose
     * them reads in units of 1. */
    return done / size;
}

size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream) {
    const unsigned char* src = (const unsigned char*)ptr;
    size_t total;
    size_t done = 0;
    size_t mine = 0; /* bytes of this call sitting in the buffer */

    if (!ptr || !stream_open(stream) || size == 0 || nmemb == 0) {
        return 0;
    }
    if ((stream->mode & LIBC_STREAM_MODE_WRITE) == 0 || nmemb > (size_t)-1 / size) {
        stream->error = 1;
        return 0;
    }
    total = size * nmemb;
    if (!stream->buf) {
        return stream_write_raw(stream, src, total) / size;
    }
    while (done < total) {
        size_t room;
        size_t n;
        if (stream->pos == 0 && total - done >= stream->buf_size) {
            done += stream_write_raw(stream, src + done, total - done);
            break;
        }
        room = stream->buf_size - stream->pos;
        n = total - done < room ? total - done : room;
        memcpy(stream->buf + stream->pos, src + done, n);
        stream->pos += n;
        done += n;
        mine += n;
        if (stream->pos == stream->buf_size) {
            if (stream_flush(stream) != 0) {
                /* This call's bytes in the dropped buffer were not stored. */
                done -= mine;
                break;
            }
            mine = 0;
        }
    }
    return done / size;
}

int fclose(FILE* stream) {
    if (!stream) {
        return EOF;
    }
    for (size_t i = 0; i < LIBC_STREAM_COUNT; ++i) {
        if (&g_streams[i] == stream && g_stream_used[i]) {
            int flushed = stream_flush(stream);
            int rc = close(stream->fd);
            free(stream->buf);
            memset(stream, 0, sizeof(*stream));
            stream->fd = -1;
            g_stream_used[i] = 0;
            return flushed != 0 ? EOF : rc;
        }
    }
    return EOF;
}

int fflush(FILE* stream) {
    if (!stream) {
        int rc = 0;
        for (size_t i = 0; i < LIBC_STREAM_COUNT; ++i) {
            if (g_stream_used[i] && stream_flush(&g_streams[i]) != 0) {
                rc = EOF;
            }
        }
        return rc;
    }
    if (!stream_open(stream)) {
        return EOF;
    }
    return stream_flush(stream);
}

int fseek(FILE* stream, long offset, int whence) {
    off_t pos;

    if (!stream_open(stream)) {
        return -1;
    }
    if (stream_flush(stream) != 0) {
        return -1;
    }
    if (stream_buffered_read(stream) && (whence == SEEK_SET || whence == SEEK_CUR)) {
        long target = whence == SEEK_SET ? offset : stream->buf_off + (long)stream->pos + offset;
        if (target < 0) {
            stream->error = 1;
            return -1;
        }
        if (target >= stream->buf_off && target <= stream->buf_off + (long)stream->len) {
            stream->pos = (size_t)(target - stream->buf_off);
            stream->eof = 0;
            stream->error = 0;
            return 0;
        }
        /* The descriptor sits at buf_off + len, not at the caller's position,
         * so a relative seek is made absolute. */
        offset = target;
        whence = SEEK_SET;
    }
    pos = lseek(stream->fd, (off_t)offset, whence);
    if (pos < 0) {
        stream->error = 1;
        return -1;
    }
    if (stream_buffered_read(stream)) {
        stream->buf_off = (long)pos;
        stream->pos = 0;
        stream->len = 0;
    }
    stream->eof = 0;
    stream->error = 0;
    return 0;
}

long ftell(FILE* stream) {
    off_t pos;

    if (!stream_open(stream)) {
        return -1L;
    }
    if (stream_buffered_read(stream)) {
        return stream->buf_off + (long)stream->pos;
    }
    if (stream_flush(stream) != 0) {
        return -1L;
    }
    pos = lseek(stream->fd, 0, SEEK_CUR);
    if (pos < 0) {
        stream->error = 1;
        return -1L;
    }
    return (long)pos;
}

void rewind(FILE* stream) {
    (void)fseek(stream, 0L, SEEK_SET);
    clearerr(stream);
}

int fgetc(FILE* stream) {
    unsigned char ch = 0;

    if (!stream_open(stream)) {
        return EOF;
    }
    if ((stream->mode & LIBC_STREAM_MODE_READ) == 0) {
        stream->error = 1;
        return EOF;
    }
    if (!stream->buf) {
        return stream_read_raw(stream, &ch, 1u) == 1u ? (int)ch : EOF;
    }
    if (stream->pos == stream->len && stream_refill(stream) != 0) {
        return EOF;
    }
    return (int)stream->buf[stream->pos++];
}

int getc(FILE* stream) {
    return fgetc(stream);
}

int ungetc(int ch, FILE* stream) {
    if (ch == EOF || !stream_open(stream) || !stream_buffered_read(stream) || stream->pos == 0) {
        return EOF;
    }
    stream->buf[--stream->pos] = (unsigned char)ch;
    stream->eof = 0;
    return (int)(unsigned char)ch;
}

int fputc(int ch, FILE* stream) {
    unsigned char out = (unsigned char)ch;
    return fwrite(&out, 1u, 1u, stream) == 1u ? (int)out : EOF;
}

int putc(int ch, FILE* stream) {
    return fputc(ch, stream);
}

int fputs(const char* s, FILE* stream) {
    size_t len;

    if (!s || !stream_open(stream)) {
        return EOF;
    }
    len = strlen(s);
    if (len == 0) {
        return 0;
    }
    return fwrite(s, 1u, len, stream) == len ? 0 : EOF;
}

char* fgets(char* s, int size, FILE* stream) {
    int pos = 0;

    if (!s || size <= 0 || !stream) {
        return NULL;
    }
    while (pos + 1 < size) {
        int ch = fgetc(stream);
        if (ch == EOF) {
            break;
        }
        s[pos++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    if (pos == 0) {
        return NULL;
    }
    s[pos] = '\0';
    return s;
}

int feof(FILE* stream) {
    return stream ? stream->eof : 0;
}

int ferror(FILE* stream) {
    return stream ? stream->error : 0;
}

void clearerr(FILE* stream) {
    if (!stream) {
        return;
    }
    stream->eof = 0;
    stream->error = 0;
}

/* vfprintf sink: batches formatted bytes and fwrites them 256 at a time, which
 * on an unbuffered standard stream is one console write per batch. */
typedef struct {
    FILE* stream;
    char data[256];
    size_t len;
    size_t total;
    int failed;
} libc_file_sink_t;

static void file_sink_flush(libc_file_sink_t* sink) {
    if (sink->len == 0 || sink->failed) {
        sink->len = 0;
        return;
    }
    if (fwrite(sink->data, 1u, sink->len, sink->stream) != sink->len) {
        sink->failed = 1;
    }
    sink->len = 0;
}

static void file_sink_emit(void* ctx, char ch) {
    libc_file_sink_t* sink = (libc_file_sink_t*)ctx;
    if (sink->len == sizeof(sink->data)) {
        file_sink_flush(sink);
    }
    sink->data[sink->len++] = ch;
    sink->total++;
}

int vfprintf(FILE* stream, const char* format, va_list args) {
    libc_file_sink_t sink;

    if (!stream_open(stream)) {
        return -1;
    }
    sink.stream = stream;
    sink.len = 0;
    sink.total = 0;
    sink.failed = 0;
    if (libc_vformat(file_sink_emit, &sink, format, args) < 0) {
        return -1;
    }
    file_sink_flush(&sink);
    if (sink.failed) {
        return -1;
    }
    return (int)sink.total;
}

int fprintf(FILE* stream, const char* format, ...) {
    int rc;
    va_list args;

    va_start(args, format);
    rc = vfprintf(stream, format, args);
    va_end(args);
    return rc;
}

static int file_scan_get(void* ctx) {
    int ch = fgetc((FILE*)ctx);
    return ch == EOF ? -1 : ch;
}

/* Give back the byte read past a field. A buffered stream steps back in its
 * buffer; an unbuffered one seeks over the byte again, one round trip. */
static void file_scan_unget(void* ctx, int ch) {
    FILE* stream = (FILE*)ctx;
    if (ungetc(ch, stream) == EOF) {
        (void)fseek(stream, -1L, SEEK_CUR);
    }
}

int vfscanf(FILE* stream, const char* format, va_list args) {
    libc_scan_source_t src = {file_scan_get, file_scan_unget, stream};

    if (!stream_open(stream)) {
        return EOF;
    }
    return libc_vscan(&src, format, args);
}

int fscanf(FILE* stream, const char* format, ...) {
    int rc;
    va_list args;

    va_start(args, format);
    rc = vfscanf(stream, format, args);
    va_end(args);
    return rc;
}
