/* stdio.h - Minimal stdio declarations: printf, snprintf, puts, FILE stub. */
#ifndef WASMOS_LIBC_STDIO_H
#define WASMOS_LIBC_STDIO_H

#include <stddef.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Stream handle. `fd` is the underlying FS descriptor, `mode` the read or
 * write right fopen granted, and eof/error are sticky flags cleared by
 * clearerr() and a successful fseek(). A file stream buffers 64 KiB in the
 * direction it was opened for (src/libc/src/stream.c): reads are served from
 * the buffer and a seek inside it costs no FS request; writes collect there
 * until the buffer fills, fflush(), fseek(), ftell(), fclose() or exit(). The
 * standard streams are unbuffered. The remaining fields are libc's. Streams
 * live in a fixed pool owned by libc, so a FILE* stays valid until fclose()
 * and must never be freed by the caller. */
typedef struct {
    int fd;
    int mode;
    int eof;
    int error;
    unsigned char* buf;
    size_t buf_size;
    size_t pos;
    size_t len;
    long buf_off;
} FILE;

#define EOF (-1)

/* `whence` selectors for fseek; the same values as unistd.h's. */
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

/* The standard streams, over descriptors 0, 1 and 2: the console, not the FS
 * manager (see unistd.h). They are not pool streams, so fclose() on one is
 * refused with -1 and the stream stays usable.
 *
 * Each is the value of a function, as C allows (C11 7.21.1), not an object:
 * a fixed-layout main module that takes the C library from libc.wlp reaches
 * the library's functions but none of its data
 * (docs/architecture/41-dynamic-libraries.md). A stream is not assignable. */
FILE* __wasmos_stdin(void);
FILE* __wasmos_stdout(void);
FILE* __wasmos_stderr(void);
#define stdin (__wasmos_stdin())
#define stdout (__wasmos_stdout())
#define stderr (__wasmos_stderr())

/* Write `len` bytes (embedded NULs included) to the console. Returns 0 on
 * success — a status, not a byte count — and a negative host-call code on
 * failure. A NULL `s`, a zero `len`, or a `len` above INT32_MAX is reported as
 * success without writing anything. */
int putsn(const char* s, size_t len);
/* Write `s` followed by a newline to the console. Returns 0 on success (not a
 * non-negative count), negative on the first failing write. */
int puts(const char* s);
/* Write `s` to `stream` with no trailing newline. Returns 0 on success, -1 on a
 * NULL/closed stream or a failed or short write, setting the stream's error
 * flag in the latter cases. */
int fputs(const char* s, FILE* stream);
/* Write one byte to stdout. Returns the byte as an unsigned char value, or EOF
 * if the write did not report exactly one byte. */
int putchar(int ch);
/* Read one byte from stdin. Returns the byte, or EOF both on error and when no
 * input is currently buffered: the console read does not block, so EOF here
 * means "nothing available right now", not necessarily end of input. */
int getchar(void);
/* Read bytes from stdin into `s` until a newline (kept in the buffer), `size`-1
 * bytes, or the console runs dry; the result is always NUL-terminated. Returns
 * the number of bytes stored, or the packed reason: WASMOS_ERR_FS_BAD_ARGS for
 * a NULL `s` or a `size` of 1 or less, or the console read's code. Because the console read does
 * not block, a partial line can be returned and the caller must keep calling to assemble a full
 * one. */
int readline(char* s, int size);
/* Format into `buffer`, writing at most `size`-1 characters plus a terminating
 * NUL. Returns the length the formatted output would have had, excluding the
 * NUL (so a value >= size means truncation), or -1 on a NULL format or a format
 * string ending in a bare '%', in which case buffer[0] is set to '\0'.
 * A NULL `buffer` or a `size` of 0 is allowed and only computes the length.
 * Supported: %c %s %d %i %u %o %x %X %p %f %F %%; the flags '-' (left-justify),
 * '0' (zero-pad numbers), '+' and ' ' (sign of a non-negative signed value); a
 * minimum field width and a precision, either of which may be '*'; and the
 * hh/h/l/ll/z length modifiers. A precision is the minimum digit count of an
 * integer (zero-filled, and no digits at all for a zero value with precision
 * 0), the maximum byte count of a string (which is then not required to be
 * NUL-terminated), and the fractional digit count of %f (default 6, capped at
 * 17). %f rounds half up on the decimal digits and is exact in the integer part
 * below 2^64. There is no %e/%g/%a; an unknown conversion is echoed verbatim. A
 * NULL %s argument prints "(null)". */
int vsnprintf(char* buffer, size_t size, const char* format, va_list args);
int snprintf(char* buffer, size_t size, const char* format, ...);
/* Format to the console through 256-byte batched writes, same conversions as
 * vsnprintf. Returns the number of characters emitted, -1 on a malformed format
 * string, or the negative host-call code of the first failed console write. */
int vprintf(const char* format, va_list args);
int printf(const char* format, ...);
/* Format to `stream`, same conversions as vsnprintf, written in 256-byte
 * batches through fwrite. Returns the number of characters formatted, or a
 * negative value on a malformed format, a NULL stream, or a failed write (which
 * also sets the stream's error flag). */
int vfprintf(FILE* stream, const char* format, va_list args);
int fprintf(FILE* stream, const char* format, ...);
/* Write out a write stream's buffered bytes; NULL flushes every open stream. A
 * read stream has nothing to flush. Returns 0, or EOF when a write failed
 * (setting the stream's error flag; the bytes are dropped). */
int fflush(FILE* stream);
/* Parse `s` against `format`. Supported: %d %i %u %o %x %X (with the integer
 * prefixes strtol accepts; %i auto-detects the base), %c, %s, %[...] scansets
 * (with '^' negation; '-' is a literal member, not a range), %n and %%; a '*'
 * assignment suppression, a maximum field width, and the hh/h/l/ll/z length
 * modifiers. Whitespace in the format matches any run of input whitespace,
 * including none. There is no floating-point conversion. Returns the number of
 * assignments, or EOF when the input ends before the first conversion. */
int vsscanf(const char* s, const char* format, va_list args);
int sscanf(const char* s, const char* format, ...);
/* As vsscanf, reading `stream`. A byte read past the end of a field is given
 * back to the stream's buffer; on an unbuffered stream it is given back with a
 * one-byte backward fseek, one FS round trip. */
int vfscanf(FILE* stream, const char* format, va_list args);
int fscanf(FILE* stream, const char* format, ...);
/* unlink(path): remove a file. 0 on success, the packed reason otherwise. */
int remove(const char* path);
/* As declared in unistd.h, where its contract is documented. */
int rename(const char* old_path, const char* new_path);
/* Open `path` as a stream. `mode` must be one of "r"/"rb" (read), "w"/"wb"
 * (create/truncate for writing) or "a"/"ab" (create/append); update modes are
 * rejected. Returns NULL on a bad mode, a failed open, or when all eight stream
 * slots are in use. */
FILE* fopen(const char* path, const char* mode);
/* Read/write `nmemb` items of `size` bytes. Returns the number of whole items
 * transferred, which is 0 on any error (with the stream's error flag set), on a
 * stream lacking the required mode, or for a NULL/zero argument. fread marks EOF
 * when it gets fewer bytes than requested. A trailing partial item is not
 * reported and its bytes are lost, since the byte count is divided by `size`.
 * fwrite counts bytes it buffered as written; a failure to write them out
 * later is reported by the call that flushes. */
size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream);
size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream);
/* Flush and close the stream and return its slot to the pool. Returns close()'s
 * result, or EOF for a failed flush, NULL, or a pointer that is not a currently
 * open stream. */
int fclose(FILE* stream);
/* Read up to `size`-1 bytes into `s`, stopping after a newline (which is kept).
 * Returns `s`, or NULL on a bad argument or when no byte could be read at all
 * (end of file or error — check feof/ferror to tell them apart). */
char* fgets(char* s, int size, FILE* stream);
/* Read one byte. Returns it as an unsigned char value, or EOF at end of file
 * (sets the eof flag) or on error (sets the error flag). */
int fgetc(FILE* stream);
int getc(FILE* stream);
/* Push `ch` back onto a buffered read stream, to be the next byte read; clears
 * the eof flag. One byte is always accepted after a successful read from the
 * stream. Returns `ch` as an unsigned char value, or EOF for an EOF argument,
 * an unbuffered or write stream, or nothing read yet. */
int ungetc(int ch, FILE* stream);
/* Write one byte. Returns it as an unsigned char value, or EOF on failure. */
int fputc(int ch, FILE* stream);
int putc(int ch, FILE* stream);
/* Seek the stream. `whence` is SEEK_SET/SEEK_CUR/SEEK_END. Returns 0 on
 * success and clears both eof and error; on failure returns -1 and sets the
 * error flag. */
int fseek(FILE* stream, long offset, int whence);
/* Current offset, or -1 on a NULL/closed stream or a failed query (which sets
 * the error flag). */
long ftell(FILE* stream);
/* fseek(stream, 0, SEEK_SET), then clear both flags. */
void rewind(FILE* stream);
/* Report and clear the sticky flags. All three treat a NULL stream as a no-op,
 * reporting 0. */
int feof(FILE* stream);
int ferror(FILE* stream);
void clearerr(FILE* stream);

#ifdef __cplusplus
}
#endif

#endif
