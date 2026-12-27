#ifndef WASMOS_LIBZSTD_H
#define WASMOS_LIBZSTD_H

/* libzstd.h - Zstandard (RFC 8878) compression and decompression over zstd
 * (libs/zstd), behind opaque handles and (pointer, length) buffers, so that a
 * caller in any language compresses without zstd's size_t error convention
 * or its ZSTD_inBuffer / ZSTD_outBuffer structs.
 *
 * Shared as libzstd.wlp (docs/architecture/41-dynamic-libraries.md): a -pie C
 * module links -lzstd, a fixed-layout main module in another language names
 * libzstd.wlp in its manifest's [libraries] needed and declares these
 * functions as `env` imports (the bindings in the SDK's share/wasmos). A
 * statically linked C module links -lzstd from libzstd.a. Both also export
 * zstd's own API (<zstd.h>: ZSTD_compress, ZSTD_compressStream2,
 * ZSTD_decompressStream, ...) unchanged, for C code written against zstd,
 * such as libcompress.wlp's zip method 93 (#1166). The build has no legacy
 * format decoders, no multithreading and no dictionary builder.
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: the WASMOS_ERR_ZSTD_* codes (abi/errors.yaml, domain
 * zstd), WASMOS_INVAL for a NULL argument (a NULL buffer is allowed only with
 * a length of 0), a level outside WASMOS_ZSTD_LEVEL_MIN..WASMOS_ZSTD_LEVEL_MAX
 * or an unknown step mode, WASMOS_NOMEM. wasmos_zstd_step also returns
 * WASMOS_ZSTD_END (1). Lengths are 32-bit: a buffer is at most 4 GiB - 1
 * bytes.
 *
 * A decoder accepts a frame whose window is at most 2^27 bytes (zstd's
 * ZSTD_WINDOWLOG_LIMIT_DEFAULT; WASMOS_ERR_ZSTD_TOO_LARGE beyond it), which
 * covers every frame zstd writes at level 19 or below without long-distance
 * matching; wasmos_zstd_set_window_max lowers or raises a decompressing
 * stream's limit. One-shot decompression writes straight into `dst` and
 * allocates no window; a decompressing stream holds the frame's window.
 *
 * A stream belongs to one thread of control at a time; the one-shot and
 * query functions keep no state. */

#include <stdint.h>

/* Compression levels: 1 is the fastest positive level, 22 the smallest
 * output; negative levels trade ratio for more speed, down to zstd's
 * ZSTD_minCLevel(). WASMOS_ZSTD_LEVEL_DEFAULT is zstd's default (3). */
#define WASMOS_ZSTD_LEVEL_DEFAULT 0
#define WASMOS_ZSTD_LEVEL_MIN (-131072)
#define WASMOS_ZSTD_LEVEL_MAX 22

/* The base-2 logarithms of the window sizes a decompressing stream accepts
 * (wasmos_zstd_set_window_max): 1 KiB to 1 GiB, 128 MiB by default. */
#define WASMOS_ZSTD_WINDOW_LOG_MIN 10u
#define WASMOS_ZSTD_WINDOW_LOG_DEFAULT 27u
#define WASMOS_ZSTD_WINDOW_LOG_MAX 30u

/* What a stream step does with its input (a `mode` argument). */
#define WASMOS_ZSTD_RUN 0u    /* move what fits; output may stay buffered */
#define WASMOS_ZSTD_FLUSH 1u  /* compression: also emit every block buffered so far */
#define WASMOS_ZSTD_FINISH 2u /* the input is the last: complete the frame */

/* wasmos_zstd_step's answer once the frame has ended. */
#define WASMOS_ZSTD_END 1

typedef struct wasmos_zstd_stream wasmos_zstd_stream_t;

/* ---- one-shot ---------------------------------------------------------------
 */

/* The largest compressed size of `len` bytes at any level, which an output
 * buffer of wasmos_zstd_compress never needs to exceed; 0 for a bound above
 * 4 GiB - 1. */
uint32_t wasmos_zstd_bound(uint32_t len);

/* Compresses the `len` bytes at `src` into one frame at `level`, with the
 * content size and a content checksum in it, written to `dst` (`cap` bytes);
 * its size goes to *out_len. WASMOS_ERR_ZSTD_NO_SPACE when it does not fit,
 * with *out_len 0. */
int32_t wasmos_zstd_compress(int32_t level, const uint8_t* src, uint32_t len, uint8_t* dst,
                             uint32_t cap, uint32_t* out_len);

/* Decompresses the frames that the `len` bytes at `src` hold -- one or more,
 * back to back, skippable frames among them (RFC 8878 3) -- into `dst` (`cap`
 * bytes); the decompressed size goes to *out_len. WASMOS_ERR_ZSTD_DATA,
 * _TRUNCATED, _DICTIONARY and _TOO_LARGE name what is wrong with the input
 * (bytes after the last frame are a frame that is corrupt or truncated) and
 * _NO_SPACE a `dst` too short for the result; on any of them *out_len is 0
 * and the bytes of `dst` are unspecified. An empty input is TRUNCATED. */
int32_t wasmos_zstd_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                               uint32_t* out_len);

/* The content size of the first frame at `src` as its header records it,
 * to *out (0 for a skippable frame). WASMOS_ERR_ZSTD_SIZE_UNKNOWN when the
 * header does not record it, _TRUNCATED when `len` ends inside the header,
 * _DATA when the bytes are no frame header, _TOO_LARGE when the header asks
 * for a window larger than zstd decodes at all (2^30 bytes on wasm32,
 * ZSTD_WINDOWLOG_MAX). Nothing beyond the header is read or checked. */
int32_t wasmos_zstd_content_size(const uint8_t* src, uint32_t len, uint64_t* out);

/* The length in bytes of the first frame at `src`, header, blocks and
 * checksum included, to *out: where the next frame starts.
 * WASMOS_ERR_ZSTD_TRUNCATED when `len` ends inside the frame, _DATA when the
 * bytes are no frame, _TOO_LARGE when its header asks for a window larger
 * than zstd decodes at all (as wasmos_zstd_content_size). The blocks'
 * headers are walked, their contents not decoded. */
int32_t wasmos_zstd_frame_length(const uint8_t* src, uint32_t len, uint32_t* out);

/* ---- streams ----------------------------------------------------------------
 * A stream compresses or decompresses one frame across any number of steps,
 * each handing it the caller's next input and output buffers. The library
 * keeps the window and any output that did not fit; the buffers are the
 * caller's and are not kept between steps. */

/* Makes a compressing stream at `level`. Its frame carries a content
 * checksum and no content size (a stream does not know its input's size). */
int32_t wasmos_zstd_compress_new(int32_t level, wasmos_zstd_stream_t** out);

/* Makes a decompressing stream. */
int32_t wasmos_zstd_decompress_new(wasmos_zstd_stream_t** out);

/* Sets the largest window a decompressing stream accepts to 2^window_log
 * bytes (WASMOS_ZSTD_WINDOW_LOG_MIN..WASMOS_ZSTD_WINDOW_LOG_MAX, default
 * WASMOS_ZSTD_WINDOW_LOG_DEFAULT); a frame that asks for more is
 * WASMOS_ERR_ZSTD_TOO_LARGE before the stream allocates for it. A stream
 * holds up to that much memory for the frame's window. WASMOS_INVAL for a
 * compressing stream, one that already stepped, or a log out of range. */
int32_t wasmos_zstd_set_window_max(wasmos_zstd_stream_t* stream, uint32_t window_log);

/* Frees a stream, ended or not; NULL is ignored. */
void wasmos_zstd_free(wasmos_zstd_stream_t* stream);

/* Moves the stream forward: it reads at most `len` bytes of `src` and writes
 * at most `cap` bytes to `dst`, and reports how many in *consumed and
 * *produced (both set on every return). Input it did not consume is the
 * caller's to hand again.
 *
 * A compressing stream takes WASMOS_ZSTD_RUN, _FLUSH or _FINISH; once a step
 * passed WASMOS_ZSTD_FINISH, every later step passes it too (else
 * WASMOS_INVAL). It answers 0 while the frame goes on -- with _FLUSH or
 * _FINISH, a step that filled `dst` has more to write -- and WASMOS_ZSTD_END
 * once _FINISH wrote the whole frame, checksum included.
 *
 * A decompressing stream treats _RUN and _FLUSH alike. It answers 0 while
 * the frame goes on, WASMOS_ZSTD_END once it read the frame's end, checked
 * its checksum and wrote all its content (bytes after the frame stay
 * unconsumed), and WASMOS_ERR_ZSTD_DATA, _DICTIONARY or _TOO_LARGE for a bad
 * frame. With _FINISH, a step that consumed all of `src` with room left in
 * `dst` but did not reach the end answers WASMOS_ERR_ZSTD_TRUNCATED. A
 * skippable frame ends with WASMOS_ZSTD_END having produced nothing.
 *
 * A step on an ended stream, or on one a step failed, answers what that step
 * answered and moves nothing. A step that moves nothing because `src` is
 * empty or `dst` is full answers 0. */
int32_t wasmos_zstd_step(wasmos_zstd_stream_t* stream, const uint8_t* src, uint32_t len,
                         uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                         uint32_t mode);

#endif /* WASMOS_LIBZSTD_H */
