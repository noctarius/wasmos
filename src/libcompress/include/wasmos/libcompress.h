#ifndef WASMOS_LIBCOMPRESS_H
#define WASMOS_LIBCOMPRESS_H

/* libcompress.h - one stream API over every compression method the build
 * carries, format detection from magic bytes, and zip archives (minizip-ng,
 * libs/minizip-ng), behind opaque handles and (pointer, length) buffers, so
 * that a caller in any language handles .gz, .zst, .bz2, .xz, .lzma and .zip
 * data without knowing which codec library decodes it.
 *
 * Shared as libcompress.wlp (docs/architecture/41-dynamic-libraries.md): a
 * -pie C module links -lcompress, a fixed-layout main module in another
 * language names libcompress.wlp in its manifest's [libraries] needed and
 * declares these functions as `env` imports (the bindings in the SDK's
 * share/wasmos). A statically linked C module links -lcompress and the codec
 * archives after it (-lz, and -lzstd, -lbz2, -llzma as the build carries
 * them). minizip-ng's own API is not exported.
 *
 * The methods are a build-time decision: deflate, zlib and gzip (libz.wlp)
 * always; zstd (libzstd.wlp), bzip2 (libbz2.wlp), xz and lzma (liblzma.wlp)
 * when the build enables their library, which libcompress.wlp then NEEDS.
 * wasmos_compress_methods says which this build carries; any other is
 * WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD, from a stream request and from a
 * zip entry alike.
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: the WASMOS_ERR_COMPRESS_* codes (abi/errors.yaml,
 * domain compress), WASMOS_INVAL for a NULL argument (a NULL buffer is
 * allowed only with a length of 0), an unknown method, direction, level or
 * step mode, a memory limit below WASMOS_COMPRESS_LIMIT_MIN, an entry index
 * out of range or a call in the wrong archive mode, WASMOS_NOMEM.
 * wasmos_compress_detect also returns a method, and wasmos_compress_step
 * and wasmos_compress_zip_entry_read WASMOS_COMPRESS_END (1). Lengths are
 * 32-bit: a buffer is at most 4 GiB - 1 bytes.
 *
 * Memory: a decoder holds what its stream asks for -- a zstd window, an xz or
 * LZMA dictionary, a bzip2 block -- only when that is within its memory
 * limit, and refuses a stream that asks for more with
 * WASMOS_ERR_COMPRESS_TOO_LARGE before allocating for it. The limit is
 * WASMOS_COMPRESS_LIMIT_DEFAULT unless the caller sets another
 * (wasmos_compress_set_limit, wasmos_compress_zip_set_limit), and a zip
 * archive applies its limit to every entry it decodes. It becomes the
 * largest zstd window (the power of two at or below it), the xz and LZMA
 * decoders' memory limit, and the largest bzip2 block size whose decoder
 * fits (4 bytes per block byte plus 64 KiB). Deflate, zlib and gzip decoders
 * take a fixed 40 KiB or so, under any limit. An encoder allocates what its
 * level needs, and no limit applies.
 *
 * A stream or archive belongs to one thread of control at a time; the
 * one-shot and query functions keep no state. */

#include <stdint.h>

/* ---- methods ----------------------------------------------------------------
 * A stream's method (a `method` argument). */
#define WASMOS_COMPRESS_AUTO 0u    /* decompression only: told by its magic */
#define WASMOS_COMPRESS_DEFLATE 1u /* raw deflate, RFC 1951 */
#define WASMOS_COMPRESS_ZLIB 2u    /* RFC 1950 */
#define WASMOS_COMPRESS_GZIP 3u    /* RFC 1952, members back to back */
#define WASMOS_COMPRESS_ZSTD 4u    /* RFC 8878, frames back to back */
#define WASMOS_COMPRESS_BZIP2 5u   /* streams back to back */
#define WASMOS_COMPRESS_XZ 6u      /* .xz streams back to back, with padding */
#define WASMOS_COMPRESS_LZMA 7u    /* .lzma (LZMA_Alone): one stream */

/* A stream's direction (a `direction` argument). */
#define WASMOS_COMPRESS_ENCODE 0u
#define WASMOS_COMPRESS_DECODE 1u

/* The method's own default level. Otherwise a level is the method's own:
 * deflate, zlib and gzip 0..9 (0 stores), zstd WASMOS_ZSTD_LEVEL_MIN..22,
 * bzip2 1..9, xz and lzma 0..9 (xz's presets). */
#define WASMOS_COMPRESS_LEVEL_DEFAULT (-2147483647 - 1)

/* A decoder's memory limit in bytes (see "Memory" above). */
#define WASMOS_COMPRESS_LIMIT_DEFAULT (128u << 20)
#define WASMOS_COMPRESS_LIMIT_MIN (1u << 20)

/* What a stream step does with its input (a `mode` argument). */
#define WASMOS_COMPRESS_RUN 0u /* move what fits; output may stay buffered */
/* Compression: also emit everything the step's input makes, so that a
 * decoder handed the output so far yields all the data so far -- for bzip2,
 * short of the bits of the flushed block's last partial byte, which the next
 * block or the stream's end completes (libbzip2's BZ_FLUSH does not pad to a
 * byte boundary, so that block decodes only then). Not for
 * WASMOS_COMPRESS_LZMA, whose format has no flush (WASMOS_INVAL). */
#define WASMOS_COMPRESS_FLUSH 1u
#define WASMOS_COMPRESS_FINISH 2u /* the input is the last: complete the stream */

/* wasmos_compress_step's and wasmos_compress_zip_entry_read's answer once
 * the stream or entry has ended. */
#define WASMOS_COMPRESS_END 1

typedef struct wasmos_compress_stream wasmos_compress_stream_t;
typedef struct wasmos_compress_zip wasmos_compress_zip_t;

/* The methods this build carries, as a mask of (1u << method): DEFLATE, ZLIB
 * and GZIP always, ZSTD, BZIP2, XZ and LZMA as the build enables their
 * codec libraries. */
uint32_t wasmos_compress_methods(void);

/* The method whose magic the `len` bytes at `buf` begin with: gzip (1F 8B),
 * zstd (28 B5 2F FD), bzip2 ("BZh" and a digit 1-9), xz (FD 37 7A 58 5A 00)
 * or a zlib header (RFC 1950 2.2: CM 8, CINFO at most 7, FCHECK valid).
 * WASMOS_ERR_COMPRESS_TRUNCATED when the bytes are too few to decide and
 * could begin one of them, WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT when they begin
 * none. Raw deflate and .lzma carry no magic and are never detected. A
 * method is detected whether or not this build carries it. */
int32_t wasmos_compress_detect(const uint8_t* buf, uint32_t len);

/* ---- one-shot ---------------------------------------------------------------
 */

/* The largest compressed size of `len` bytes in `method` at any level, which
 * an output buffer of wasmos_compress_compress never needs to exceed; 0 for
 * a method this build does not carry, for WASMOS_COMPRESS_LZMA (whose
 * encoder has no bound) or for a bound above 4 GiB - 1. */
uint32_t wasmos_compress_bound(uint32_t method, uint32_t len);

/* Compresses the `len` bytes at `src` into one stream of `method` at
 * `level`, written to `dst` (`cap` bytes); its size goes to *out_len.
 * WASMOS_ERR_COMPRESS_NO_SPACE when it does not fit. *out_len is 0 on every
 * failure. */
int32_t wasmos_compress_compress(uint32_t method, int32_t level, const uint8_t* src, uint32_t len,
                                 uint8_t* dst, uint32_t cap, uint32_t* out_len);

/* Decompresses the `len` bytes at `src` -- of `method`, or of the method
 * their magic names (WASMOS_COMPRESS_AUTO) -- into `dst` (`cap` bytes) under
 * WASMOS_COMPRESS_LIMIT_DEFAULT, as a decompressing stream does with one
 * WASMOS_COMPRESS_FINISH step; the decompressed size goes to *out_len.
 * WASMOS_ERR_COMPRESS_TRAILING when bytes follow the end that begin no other
 * stream, _NO_SPACE when `dst` is too short; on any failure *out_len is 0
 * and the bytes of `dst` are unspecified. */
int32_t wasmos_compress_decompress(uint32_t method, const uint8_t* src, uint32_t len, uint8_t* dst,
                                   uint32_t cap, uint32_t* out_len);

/* ---- streams ----------------------------------------------------------------
 * A stream compresses one stream of its method, or decompresses one or more,
 * across any number of steps, each handing it the caller's next input and
 * output buffers. The library keeps the codec's state and any output that
 * did not fit; the buffers are the caller's and are not kept between steps. */

/* Makes a stream of `method` in `direction` (WASMOS_COMPRESS_ENCODE or
 * _DECODE) at `level` (compression; ignored when decoding).
 * WASMOS_COMPRESS_AUTO decodes only. */
int32_t wasmos_compress_new(uint32_t method, uint32_t direction, int32_t level,
                            wasmos_compress_stream_t** out);

/* Sets a decompressing stream's memory limit to `limit` bytes (at least
 * WASMOS_COMPRESS_LIMIT_MIN). WASMOS_INVAL for a compressing stream or one
 * that already stepped. */
int32_t wasmos_compress_set_limit(wasmos_compress_stream_t* stream, uint32_t limit);

/* The stream's method to *out: an AUTO stream's is WASMOS_COMPRESS_AUTO
 * until its first bytes decided it. */
int32_t wasmos_compress_method(const wasmos_compress_stream_t* stream, uint32_t* out);

/* Frees a stream, ended or not; NULL is ignored. */
void wasmos_compress_free(wasmos_compress_stream_t* stream);

/* Moves the stream forward: it reads at most `len` bytes of `src` and writes
 * at most `cap` bytes to `dst`, and reports how many in *consumed and
 * *produced (both set on every return). Input it did not consume is the
 * caller's to hand again.
 *
 * A compressing stream takes WASMOS_COMPRESS_RUN, _FLUSH or _FINISH. _FLUSH
 * and _FINISH cover the input of the step that passes them: until a step
 * consumed it all and wrote all the output it makes, every later step hands
 * at least the bytes of it not yet consumed. Once a step passed _FINISH,
 * every later step passes it too and hands exactly the covered bytes not yet
 * consumed -- none once they are all consumed. A step that breaks these
 * rules answers WASMOS_INVAL and moves nothing. It answers 0 while the
 * stream goes on -- with _FLUSH or _FINISH, a step that filled `dst` has more
 * to write -- and WASMOS_COMPRESS_END once _FINISH wrote the whole stream.
 *
 * A decompressing stream treats _RUN and _FLUSH alike and answers 0 while
 * the input goes on. Deflate, zlib and lzma end at their stream's end
 * (WASMOS_COMPRESS_END, bytes after it unconsumed). Gzip, zstd, bzip2 and xz
 * go on across members, frames or streams: after one ends the stream answers
 * 0 until the next byte, or a _FINISH step with an empty `src`, decides --
 * gzip's 1F, bzip2's 'B' and xz's FD (after stream padding) begin the next,
 * any other byte ends the input (WASMOS_COMPRESS_END, the byte unconsumed),
 * and so does that _FINISH; for zstd every byte begins the next frame. An
 * AUTO stream consumes up to six bytes before its method is decided
 * (WASMOS_ERR_COMPRESS_UNKNOWN_FORMAT when they name none,
 * _UNSUPPORTED_METHOD when they name one this build does not carry). With
 * _FINISH, a step that consumed all of `src` with room left in `dst` inside
 * a stream answers WASMOS_ERR_COMPRESS_TRUNCATED. WASMOS_ERR_COMPRESS_DATA
 * and _TOO_LARGE name a stream that cannot be decoded.
 *
 * A step on an ended stream, or on one a step failed, answers what that step
 * answered and moves nothing. Apart from the answers above, a step that moves
 * nothing because `src` is empty or `dst` is full answers 0. */
int32_t wasmos_compress_step(wasmos_compress_stream_t* stream, const uint8_t* src, uint32_t len,
                             uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                             uint32_t mode);

/* ---- zip archives -----------------------------------------------------------
 * An archive is opened for reading -- from memory or from a file -- or
 * created for writing. Reading validates the whole central directory when
 * the archive is opened, ZIP64 records included, and keeps every entry's
 * metadata, so no later query reads the archive. Entries are numbered from
 * 0 in central-directory order.
 *
 * An entry decodes under the archive's memory limit, and its data is checked
 * against its central directory: decoding stops with
 * WASMOS_ERR_COMPRESS_OVERSIZE at the first byte past the declared size, so
 * no entry yields more than it declares, and the end of the data must meet
 * the declared size (_SIZE_MISMATCH) and CRC-32 (_CRC). Encrypted entries
 * are refused (_ENCRYPTED), and so are methods this build does not carry
 * (_UNSUPPORTED_METHOD). */

/* Zip compression methods (APPNOTE 4.4.5), as wasmos_compress_zip_stat
 * reports them and wasmos_compress_zip_add takes them. STORE and DEFLATE
 * always; BZIP2, LZMA, ZSTD and XZ when the build carries the stream method
 * of the same name (LZMA: WASMOS_COMPRESS_LZMA). */
#define WASMOS_COMPRESS_ZIP_STORE 0u
#define WASMOS_COMPRESS_ZIP_DEFLATE 8u
#define WASMOS_COMPRESS_ZIP_BZIP2 12u
#define WASMOS_COMPRESS_ZIP_LZMA 14u
#define WASMOS_COMPRESS_ZIP_ZSTD 93u
#define WASMOS_COMPRESS_ZIP_XZ 95u

/* wasmos_compress_zip_stat's `flags`. */
#define WASMOS_COMPRESS_ZIP_DIR 1u       /* a directory */
#define WASMOS_COMPRESS_ZIP_SYMLINK 2u   /* a symbolic link */
#define WASMOS_COMPRESS_ZIP_ENCRYPTED 4u /* encrypted; never decoded */

/* Opens the archive the `len` bytes at `data` hold. The bytes are the
 * caller's and must outlive the archive. WASMOS_ERR_COMPRESS_FORMAT when they
 * are no zip archive or its central directory is corrupt or truncated. */
int32_t wasmos_compress_zip_open(const uint8_t* data, uint32_t len, wasmos_compress_zip_t** out);

/* Opens the archive file at the `path_len` bytes of `path` (not
 * NUL-terminated). WASMOS_ERR_COMPRESS_IO when it cannot be opened or read,
 * _FORMAT as wasmos_compress_zip_open. The file stays open until the
 * archive is freed.
 * TODO(#1186): files of 2 GiB and more cannot be read: WASMOS libc's fseek
 * and ftell take a 32-bit long, and it has no fseeko. */
int32_t wasmos_compress_zip_open_path(const char* path, uint32_t path_len,
                                      wasmos_compress_zip_t** out);

/* Makes an empty archive in memory to add entries to
 * (wasmos_compress_zip_add); wasmos_compress_zip_finish completes it and
 * wasmos_compress_zip_data hands out its bytes. */
int32_t wasmos_compress_zip_create(wasmos_compress_zip_t** out);

/* Makes an empty archive that wasmos_compress_zip_finish writes to the file
 * at the `path_len` bytes of `path`, created or truncated then.
 * TODO(#1186): the archive is assembled in memory and written whole by
 * wasmos_compress_zip_finish: WASMOS libc's fopen has no update mode in
 * which minizip-ng could rewrite a local header in place. */
int32_t wasmos_compress_zip_create_path(const char* path, uint32_t path_len,
                                        wasmos_compress_zip_t** out);

/* Sets a reading archive's memory limit to `limit` bytes (at least
 * WASMOS_COMPRESS_LIMIT_MIN): every entry decoded after it decodes within
 * it. WASMOS_INVAL for a writing archive or while an entry is open. */
int32_t wasmos_compress_zip_set_limit(wasmos_compress_zip_t* zip, uint32_t limit);

/* Frees an archive and closes its file; NULL is ignored. A writing archive
 * not finished is discarded, and its file is not written. */
void wasmos_compress_zip_free(wasmos_compress_zip_t* zip);

/* The number of entries to *out. */
int32_t wasmos_compress_zip_count(const wasmos_compress_zip_t* zip, uint32_t* out);

/* The index of the first entry whose name is the `len` bytes of `name`
 * (compared byte for byte), to *index. WASMOS_ERR_COMPRESS_NOT_FOUND when no
 * entry has it. */
int32_t wasmos_compress_zip_find(const wasmos_compress_zip_t* zip, const char* name, uint32_t len,
                                 uint32_t* index);

/* Copies entry `index`'s name, as the archive stores it and without a NUL,
 * to `out` (`cap` bytes); its length goes to *out_len, also when it does not
 * fit (WASMOS_ERR_COMPRESS_NO_SPACE, nothing copied). */
int32_t wasmos_compress_zip_name(const wasmos_compress_zip_t* zip, uint32_t index, char* out,
                                 uint32_t cap, uint32_t* out_len);

/* Entry `index`'s metadata, from its central directory record: its
 * uncompressed and compressed sizes, zip method (WASMOS_COMPRESS_ZIP_*, or
 * any other number the archive names), CRC-32, modification time (seconds
 * since 1970-01-01 UTC; the DOS time of a record without an extended
 * timestamp, read as UTC) and WASMOS_COMPRESS_ZIP_* flags. Any out pointer
 * may be NULL. */
int32_t wasmos_compress_zip_stat(const wasmos_compress_zip_t* zip, uint32_t index, uint64_t* size,
                                 uint64_t* compressed_size, uint32_t* method, uint32_t* crc32,
                                 int64_t* mtime, uint32_t* flags);

/* Decompresses entry `index` whole into `dst` (`cap` bytes) and checks it
 * (see above); its size goes to *out_len. WASMOS_ERR_COMPRESS_NO_SPACE,
 * before anything is decoded, when its declared size is larger than `cap`.
 * *out_len is 0 on every failure. WASMOS_INVAL while an entry is open. */
int32_t wasmos_compress_zip_read(wasmos_compress_zip_t* zip, uint32_t index, uint8_t* dst,
                                 uint32_t cap, uint32_t* out_len);

/* Opens entry `index` for wasmos_compress_zip_entry_read, closing the entry
 * open before it. One entry is open at a time. */
int32_t wasmos_compress_zip_entry_open(wasmos_compress_zip_t* zip, uint32_t index);

/* Decompresses the next bytes of the open entry into `dst` (`cap` bytes);
 * how many to *produced. Answers 0 while the entry goes on, and
 * WASMOS_COMPRESS_END once its data has ended at its declared size with its
 * CRC-32 matching (that step may have produced bytes too); a failure is
 * answered again by every later read. WASMOS_INVAL when no entry is open. */
int32_t wasmos_compress_zip_entry_read(wasmos_compress_zip_t* zip, uint8_t* dst, uint32_t cap,
                                       uint32_t* produced);

/* Closes the open entry, whether or not it was read to its end; one not open
 * is ignored. */
void wasmos_compress_zip_entry_close(wasmos_compress_zip_t* zip);

/* Extracts entry `index` under the directory at the `dir_len` bytes of `dir`
 * (not NUL-terminated), which must exist: a directory entry becomes a
 * directory, a file entry a file (created or truncated), and the directories
 * its name passes through are created. The name must stay inside `dir`:
 * WASMOS_ERR_COMPRESS_UNSAFE_NAME, before anything is created, for an empty
 * name, one that starts with '/', holds a backslash, starts with a drive
 * prefix ("C:"), has a ".." component, or reaches a path that already exists
 * as a symbolic link. A symbolic link entry is _UNSUPPORTED_ENTRY. A file
 * whose data fails a check is removed. WASMOS_ERR_COMPRESS_IO when a
 * directory or the file cannot be created or written.
 * TODO(#1187): the entry's modification time and permissions are not set:
 * WASMOS libc has no utime or chmod. */
int32_t wasmos_compress_zip_extract(wasmos_compress_zip_t* zip, uint32_t index, const char* dir,
                                    uint32_t dir_len);

/* Adds an entry named by the `name_len` bytes of `name` to a writing
 * archive: the `len` bytes at `data` compressed with zip method `method` at
 * `level` (wasmos_compress_new's levels; zstd 1..22 only), modified at
 * `mtime` (seconds since 1970-01-01 UTC). A level of 0 stores the entry
 * whatever the method, as minizip-ng does. A name ending in '/' is a
 * directory and takes no data. An archive of more than 65535 entries gets
 * ZIP64 records. The classic format's other limit, 4 GiB in an entry or an
 * offset, is not reached: `len` is 32-bit and a writing archive, assembled
 * in memory whether it goes to a path or not, ends below 4 GiB (#1186).
 * WASMOS_ERR_COMPRESS_UNSUPPORTED_METHOD for a method this build does not
 * carry; WASMOS_ERR_COMPRESS_TOO_LARGE once the archive would pass 4 GiB;
 * WASMOS_INVAL for a reading or finished archive, an empty name or one
 * longer than 65535 bytes. A failure part way spends the archive: every later
 * call answers it. */
int32_t wasmos_compress_zip_add(wasmos_compress_zip_t* zip, const char* name, uint32_t name_len,
                                const uint8_t* data, uint32_t len, uint32_t method, int32_t level,
                                int64_t mtime);

/* Completes a writing archive: writes its central directory and, for a path
 * archive, the file. No entry can be added after.
 * WASMOS_ERR_COMPRESS_TOO_LARGE when the central directory would take the
 * archive past 4 GiB; WASMOS_ERR_COMPRESS_IO when the file cannot be
 * written. */
int32_t wasmos_compress_zip_finish(wasmos_compress_zip_t* zip);

/* A finished memory archive's bytes: *data stays valid until the archive is
 * freed. WASMOS_INVAL for an archive not finished, read or written to a
 * path. */
int32_t wasmos_compress_zip_data(const wasmos_compress_zip_t* zip, const uint8_t** data,
                                 uint32_t* len);

#endif /* WASMOS_LIBCOMPRESS_H */
