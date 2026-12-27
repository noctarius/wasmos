#ifndef WASMOS_LIBZ_H
#define WASMOS_LIBZ_H

/* libz.h - deflate (RFC 1951), zlib (RFC 1950) and gzip (RFC 1952)
 * compression and decompression over zlib-ng in zlib-compat mode
 * (libs/zlib-ng), behind opaque handles and (pointer, length) buffers, so that
 * a caller in any language compresses without laying out zlib's z_stream.
 *
 * Shared as libz.wlp (docs/architecture/41-dynamic-libraries.md): a -pie C
 * module links -lz, a fixed-layout main module in another language names
 * libz.wlp in its manifest's [libraries] needed and declares these functions
 * as `env` imports (the bindings in the SDK's share/wasmos). A statically
 * linked C module links -lz from libz.a. Both also export zlib's own API
 * (<zlib.h>: deflateInit2_, inflate, crc32, ...) unchanged, for C code written
 * against zlib, such as libcompress.wlp's minizip-ng (#1166).
 * TODO(#1167): zlib.h's gzFile functions (gzopen, gzread, gzwrite, ...) are
 * not built, so a module that calls one fails to link or to load.
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: the WASMOS_ERR_ZLIB_* codes (abi/errors.yaml, domain
 * zlib), WASMOS_INVAL for a NULL argument (a NULL buffer is allowed only with
 * a length of 0) or an unknown format, level or flush, WASMOS_NOMEM.
 * wasmos_z_step also returns WASMOS_Z_END (1). Lengths are 32-bit: a buffer
 * is at most 4 GiB - 1 bytes.
 *
 * A stream belongs to one thread of control at a time; the one-shot and
 * checksum functions keep no state. */

#include <stdint.h>

/* The container around the deflate data (a `format` argument). */
#define WASMOS_Z_DEFLATE 0u /* raw deflate, no header or check value (RFC 1951) */
#define WASMOS_Z_ZLIB 1u    /* a 2-byte header and an Adler-32 (RFC 1950) */
#define WASMOS_Z_GZIP 2u    /* a gzip member: header, CRC-32 and length (RFC 1952) */
/* Decompression only: zlib or gzip, told apart by the stream's first bytes. */
#define WASMOS_Z_AUTO 3u

/* Compression levels: 0 stores, 1 is the fastest, 9 the smallest;
 * WASMOS_Z_LEVEL_DEFAULT is zlib's default (6). */
#define WASMOS_Z_LEVEL_DEFAULT (-1)
#define WASMOS_Z_LEVEL_MAX 9

/* What a stream step does with its input (a `flush` argument). */
#define WASMOS_Z_RUN 0u    /* move what fits; output may stay buffered */
#define WASMOS_Z_FLUSH 1u  /* compression: also emit everything buffered, to a byte boundary */
#define WASMOS_Z_FINISH 2u /* the input is the last: complete the stream */

/* wasmos_z_step's answer once the stream has ended. */
#define WASMOS_Z_END 1

typedef struct wasmos_z_stream wasmos_z_stream_t;

/* ---- one-shot ---------------------------------------------------------------
 */

/* The largest compressed size of `len` bytes in `format` at any level, which
 * an output buffer of wasmos_z_compress never needs to exceed; 0 for an
 * unknown format or a bound above 4 GiB - 1. */
uint32_t wasmos_z_bound(uint32_t format, uint32_t len);

/* Compresses the `len` bytes at `src` into one complete stream of `format`
 * (WASMOS_Z_DEFLATE, _ZLIB or _GZIP) at `level`, written to `dst` (`cap`
 * bytes); its size goes to *out_len. WASMOS_ERR_ZLIB_NO_SPACE when it does
 * not fit, with *out_len 0. */
int32_t wasmos_z_compress(uint32_t format, int32_t level, const uint8_t* src, uint32_t len,
                          uint8_t* dst, uint32_t cap, uint32_t* out_len);

/* Decompresses the one stream of `format` that the `len` bytes at `src` hold
 * into `dst` (`cap` bytes); the decompressed size goes to *out_len. Gzip
 * input (WASMOS_Z_GZIP, or WASMOS_Z_AUTO starting with a gzip header) may
 * hold several members back to back (RFC 1952 2.2: pigz, bgzip,
 * `cat a.gz b.gz`), which decompress to their contents in order; a byte
 * after a member begins another when it is ID1 (0x1f). WASMOS_ERR_ZLIB_DATA,
 * _TRUNCATED, _TRAILING (bytes after the stream, or after the last member,
 * that begin none), _DICTIONARY name what is wrong with the input and
 * _NO_SPACE a `dst` too short for the result; on any of them *out_len is 0
 * and the bytes of `dst` are unspecified. */
int32_t wasmos_z_decompress(uint32_t format, const uint8_t* src, uint32_t len, uint8_t* dst,
                            uint32_t cap, uint32_t* out_len);

/* The CRC-32 (ISO 3309, the gzip check value) of `crc` continued over the
 * `len` bytes at `buf`; start with 0. */
uint32_t wasmos_z_crc32(uint32_t crc, const uint8_t* buf, uint32_t len);

/* The Adler-32 (RFC 1950 8.2, the zlib check value) of `adler` continued over
 * the `len` bytes at `buf`; start with 1. */
uint32_t wasmos_z_adler32(uint32_t adler, const uint8_t* buf, uint32_t len);

/* ---- streams ----------------------------------------------------------------
 * A stream compresses or decompresses one stream of its format across any
 * number of steps, each handing it the caller's next input and output
 * buffers. The library keeps the window and any output that did not fit; the
 * buffers are the caller's and are not kept between steps. */

/* Makes a compressing stream of `format` (WASMOS_Z_DEFLATE, _ZLIB or _GZIP) at
 * `level`. */
int32_t wasmos_z_deflate_new(uint32_t format, int32_t level, wasmos_z_stream_t** out);

/* Makes a decompressing stream of `format` (any WASMOS_Z_* format). */
int32_t wasmos_z_inflate_new(uint32_t format, wasmos_z_stream_t** out);

/* Frees a stream, ended or not; NULL is ignored. */
void wasmos_z_free(wasmos_z_stream_t* stream);

/* Moves the stream forward: it reads at most `len` bytes of `src` and writes
 * at most `cap` bytes to `dst`, and reports how many in *consumed and
 * *produced (both set on every return). Input it did not consume is the
 * caller's to hand again.
 *
 * A compressing stream takes WASMOS_Z_RUN, _FLUSH or _FINISH; once a step
 * passed WASMOS_Z_FINISH, every later step passes it too, and once such a
 * step consumed all of its `src`, every later step passes an empty `src`
 * (else WASMOS_INVAL, moving nothing). It answers 0 while the stream goes on
 * -- with _FLUSH or _FINISH, a step that filled `dst` has more to write --
 * and WASMOS_Z_END once _FINISH wrote the whole stream, trailer included.
 *
 * A decompressing stream treats _RUN and _FLUSH alike. It answers 0 while the
 * stream goes on, WASMOS_Z_END once it read the stream's end and checked its
 * check value (bytes after the end stay unconsumed), and
 * WASMOS_ERR_ZLIB_DATA or _DICTIONARY for a bad stream. A gzip stream goes on
 * across members as wasmos_z_decompress does: after a member's end it
 * answers 0 until the next byte, or a _FINISH step with an empty `src`,
 * decides -- ID1 begins the next member, any other byte ends the stream
 * (WASMOS_Z_END, the byte unconsumed), and so does that _FINISH. With
 * _FINISH, a step that consumed all of `src` with room left in `dst` inside
 * a member answers WASMOS_ERR_ZLIB_TRUNCATED.
 *
 * A step on an ended stream answers WASMOS_Z_END and moves nothing. Apart
 * from the answers above, a step that moves nothing because `src` is empty
 * or `dst` is full answers 0. */
int32_t wasmos_z_step(wasmos_z_stream_t* stream, const uint8_t* src, uint32_t len,
                      uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                      uint32_t flush);

#endif /* WASMOS_LIBZ_H */
