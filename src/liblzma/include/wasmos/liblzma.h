#ifndef WASMOS_LIBLZMA_H
#define WASMOS_LIBLZMA_H

/* liblzma.h - .xz compression and decompression over liblzma (libs/xz,
 * xz-utils), behind opaque handles and (pointer, length) buffers, so that a
 * caller in any language compresses without laying out liblzma's
 * lzma_stream or following its LZMA_SYNC_FLUSH / LZMA_FINISH sequencing
 * rules.
 *
 * Shared as liblzma.wlp (docs/architecture/41-dynamic-libraries.md): a -pie
 * C module links -llzma, a fixed-layout main module in another language
 * names liblzma.wlp in its manifest's [libraries] needed and declares these
 * functions as `env` imports (the bindings in the SDK's share/wasmos). A
 * statically linked C module links -llzma from liblzma.a. Both also export
 * liblzma's own API (<lzma.h>: lzma_easy_encoder, lzma_stream_decoder,
 * lzma_alone_encoder, lzma_raw_decoder, ...) unchanged, for C code written
 * against liblzma, such as libcompress.wlp's zip methods 14 and 95 (#1166)
 * and the .lzma format this header does not cover. liblzma is built without
 * threads: lzma_stream_encoder_mt, lzma_stream_encoder_mt_memusage and
 * lzma_stream_decoder_mt, which <lzma.h> declares, are not defined, so a
 * module that calls one fails to link or to load
 * (scripts/buildgen/xz_sources.py).
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: the WASMOS_ERR_LZMA_* codes (abi/errors.yaml, domain
 * lzma), WASMOS_INVAL for a NULL argument (a NULL buffer is allowed only
 * with a length of 0), a preset outside WASMOS_LZMA_PRESET_MIN..
 * WASMOS_LZMA_PRESET_MAX (with or without WASMOS_LZMA_EXTREME), a check
 * other than the four below, a memory limit of 0, an unknown step mode,
 * WASMOS_NOMEM. wasmos_lzma_step also returns WASMOS_LZMA_END (1). Lengths
 * are 32-bit: a buffer is at most 4 GiB - 1 bytes.
 *
 * Memory: a decoder allocates what a stream's block headers ask for --
 * mostly the LZMA2 dictionary, up to 1.5 GiB -- once liblzma's estimate of
 * it is within the decoder's memory limit; a stream that needs more is
 * WASMOS_ERR_LZMA_TOO_LARGE before the decoder allocates for it. The limit
 * is WASMOS_LZMA_MEMLIMIT_DEFAULT unless the caller passes another
 * (wasmos_lzma_decompress's `memlimit`, wasmos_lzma_set_memlimit). Decoding
 * a stream made at preset N takes about its dictionary size (preset 0:
 * 256 KiB, 6: 8 MiB, 9: 64 MiB) plus 64 KiB; a stream of a sequence is
 * decoded in the memory of the one before it. An encoder allocates what its
 * preset needs and no limit applies: about 2.7 MiB at preset 0, 93 MiB at 6
 * and 674 MiB at 9 (lzma_easy_encoder_memusage).
 *
 * A stream belongs to one thread of control at a time; the one-shot functions
 * keep no state. */

#include <stdint.h>

/* Compression presets, as xz's -0..-9: higher compresses better and needs
 * more memory and time. WASMOS_LZMA_EXTREME, or-ed into a preset, spends more
 * time for a slightly smaller result at the same memory (xz -e). */
#define WASMOS_LZMA_PRESET_MIN 0u
#define WASMOS_LZMA_PRESET_DEFAULT 6u
#define WASMOS_LZMA_PRESET_MAX 9u
#define WASMOS_LZMA_EXTREME 0x80000000u

/* The integrity check a compressor stores per block (the .xz Check ID, xz
 * file format 2.1.1.2), which the decoder verifies. */
#define WASMOS_LZMA_CHECK_NONE 0u
#define WASMOS_LZMA_CHECK_CRC32 1u
#define WASMOS_LZMA_CHECK_CRC64 4u /* xz's default */
#define WASMOS_LZMA_CHECK_SHA256 10u

/* A decoder's memory limit, in bytes, when the caller names none: enough for
 * every stream xz makes at its presets (-9e: 65 MiB). */
#define WASMOS_LZMA_MEMLIMIT_DEFAULT (128u << 20)

/* What a stream step does with its input (a `mode` argument). */
#define WASMOS_LZMA_RUN 0u /* move what fits; output may stay buffered */
/* Compression: also emit everything the step's input makes, so that a
 * decoder handed the output so far yields all the data so far (liblzma's
 * LZMA_SYNC_FLUSH). */
#define WASMOS_LZMA_FLUSH 1u
#define WASMOS_LZMA_FINISH 2u /* the input is the last: complete the stream */

/* wasmos_lzma_step's answer once the stream has ended. */
#define WASMOS_LZMA_END 1

typedef struct wasmos_lzma_stream wasmos_lzma_stream_t;

/* ---- one-shot ---------------------------------------------------------------
 */

/* The size of an output buffer wasmos_lzma_compress needs for `len` bytes at
 * any preset and check (liblzma's lzma_stream_buffer_bound); 0 for a bound
 * above 4 GiB - 1. */
uint32_t wasmos_lzma_bound(uint32_t len);

/* Compresses the `len` bytes at `src` into one .xz stream at `preset` with
 * the integrity check `check`, written to `dst` (`cap` bytes); its size goes
 * to *out_len. WASMOS_ERR_LZMA_NO_SPACE when it does not fit. *out_len is 0
 * on every failure. */
int32_t wasmos_lzma_compress(uint32_t preset, uint32_t check, const uint8_t* src, uint32_t len,
                             uint8_t* dst, uint32_t cap, uint32_t* out_len);

/* Decompresses the .xz streams that the `len` bytes at `src` hold -- one or
 * more, each optionally followed by stream padding (zero bytes, a multiple
 * of four; xz file format 2.2) -- into `dst` (`cap` bytes), their contents
 * in order; the decompressed size goes to *out_len. A byte after a stream
 * and its padding begins another when it is 0xFD. Each stream decodes within
 * `memlimit` bytes (WASMOS_LZMA_MEMLIMIT_DEFAULT, or another bound).
 * WASMOS_ERR_LZMA_DATA, _TRUNCATED, _TRAILING (bytes after the last stream
 * that begin none), _TOO_LARGE and _OPTIONS name what is wrong with the
 * input and _NO_SPACE a `dst` too short for the result; on any of them
 * *out_len is 0 and the bytes of `dst` are unspecified. An empty input is
 * TRUNCATED. */
int32_t wasmos_lzma_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                               uint32_t memlimit, uint32_t* out_len);

/* ---- streams ----------------------------------------------------------------
 * A stream compresses one .xz stream, or decompresses a sequence of them,
 * across any number of steps, each handing it the caller's next input and
 * output buffers. The library keeps the dictionary and any output that did
 * not fit; the buffers are the caller's and are not kept between steps. */

/* Makes a compressing stream at `preset` with the integrity check `check`. */
int32_t wasmos_lzma_compress_new(uint32_t preset, uint32_t check, wasmos_lzma_stream_t** out);

/* Makes a decompressing stream with the memory limit
 * WASMOS_LZMA_MEMLIMIT_DEFAULT. */
int32_t wasmos_lzma_decompress_new(wasmos_lzma_stream_t** out);

/* Sets a decompressing stream's memory limit to `memlimit` bytes; a stream
 * that needs more is WASMOS_ERR_LZMA_TOO_LARGE before the decoder allocates
 * for it. WASMOS_INVAL for a compressing stream, one that already stepped,
 * or a limit of 0. */
int32_t wasmos_lzma_set_memlimit(wasmos_lzma_stream_t* stream, uint32_t memlimit);

/* Frees a stream, ended or not; NULL is ignored. */
void wasmos_lzma_free(wasmos_lzma_stream_t* stream);

/* Moves the stream forward: it reads at most `len` bytes of `src` and writes
 * at most `cap` bytes to `dst`, and reports how many in *consumed and
 * *produced (both set on every return). Input it did not consume is the
 * caller's to hand again.
 *
 * A compressing stream takes WASMOS_LZMA_RUN, _FLUSH or _FINISH. _FLUSH and
 * _FINISH cover the input of the step that passes them: until a step
 * consumed it all and wrote all the output it makes, every later step hands
 * at least the bytes of it not yet consumed (else WASMOS_INVAL, moving
 * nothing); bytes beyond them are compressed after the flush. Once a step
 * passed WASMOS_LZMA_FINISH, every later step passes it too and hands
 * exactly the covered bytes not yet consumed -- none once they are all
 * consumed (else WASMOS_INVAL, moving nothing). It answers 0 while the
 * stream goes on -- with _FLUSH or _FINISH, a step that filled `dst` has
 * more to write -- and WASMOS_LZMA_END once _FINISH wrote the whole stream,
 * its index and footer included.
 *
 * A decompressing stream treats _RUN and _FLUSH alike. It answers 0 while
 * the input goes on, and WASMOS_ERR_LZMA_DATA, _TOO_LARGE or _OPTIONS for a
 * bad stream. It goes on across streams as wasmos_lzma_decompress does:
 * after a stream's end it consumes stream padding and answers 0 until the
 * next other byte, or a _FINISH step with an empty `src`, decides -- 0xFD
 * begins the next stream, any other byte ends the input (WASMOS_LZMA_END,
 * the byte unconsumed), and so does that _FINISH; padding that is not a
 * multiple of four bytes is WASMOS_ERR_LZMA_DATA. With _FINISH, a step that
 * consumed all of `src` with room left in `dst` inside a stream answers
 * WASMOS_ERR_LZMA_TRUNCATED.
 *
 * A step on an ended stream, or on one a step failed, answers what that step
 * answered and moves nothing. Apart from the answers above, a step that moves
 * nothing because `src` is empty or `dst` is full answers 0. */
int32_t wasmos_lzma_step(wasmos_lzma_stream_t* stream, const uint8_t* src, uint32_t len,
                         uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                         uint32_t mode);

#endif /* WASMOS_LIBLZMA_H */
