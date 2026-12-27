#ifndef WASMOS_LIBBZ2_H
#define WASMOS_LIBBZ2_H

/* libbz2.h - bzip2 compression and decompression over libbzip2
 * (libs/bzip2), behind opaque handles and (pointer, length) buffers, so that
 * a caller in any language compresses without laying out libbzip2's
 * bz_stream or following its BZ_FLUSH / BZ_FINISH sequencing rules.
 *
 * Shared as libbz2.wlp (docs/architecture/41-dynamic-libraries.md): a -pie C
 * module links -lbz2, a fixed-layout main module in another language names
 * libbz2.wlp in its manifest's [libraries] needed and declares these
 * functions as `env` imports (the bindings in the SDK's share/wasmos). A
 * statically linked C module links -lbz2 from libbz2.a. Both also export
 * libbzip2's own API (<bzlib.h>: BZ2_bzCompressInit, BZ2_bzDecompress,
 * BZ2_bzBuffToBuffCompress, ...) unchanged, for C code written against
 * libbzip2, such as libcompress.wlp's zip method 12 (#1166).
 * TODO(#1174): bzlib.h's BZFILE functions (BZ2_bzReadOpen, BZ2_bzRead,
 * BZ2_bzopen, ...) are not built, so a module that calls one fails to link
 * or to load.
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: the WASMOS_ERR_BZIP2_* codes (abi/errors.yaml,
 * domain bzip2), WASMOS_INVAL for a NULL argument (a NULL buffer is allowed
 * only with a length of 0), a level outside WASMOS_BZ2_LEVEL_MIN..
 * WASMOS_BZ2_LEVEL_MAX, an unknown flag or step mode, WASMOS_NOMEM.
 * wasmos_bz2_step also returns WASMOS_BZ2_END (1). Lengths are 32-bit: a
 * buffer is at most 4 GiB - 1 bytes.
 *
 * Memory: a decoder allocates per stream what the stream's header asks for,
 * its block size (the level digit of "BZh1".."BZh9", 100 000 to 900 000
 * bytes): 4 bytes per block byte (3.6 MB at level 9) plus about 64 KiB of
 * tables, or 2.5 bytes per block byte (2.25 MB at level 9) for a stream made
 * with WASMOS_BZ2_SMALL, which decodes about half as fast. Nothing a header
 * says makes a decoder allocate more; wasmos_bz2_set_block_max lowers a
 * decompressing stream's bound. A compressor allocates 8 bytes per block
 * byte plus about 310 KiB of tables (7.52 MB at level 9). A stream of a
 * sequence is decoded after the previous one's decoder is freed.
 *
 * A stream belongs to one thread of control at a time; the one-shot functions
 * keep no state. */

#include <stdint.h>

/* Compression levels: the block size in units of 100 000 bytes. 1 needs the
 * least memory, 9 (bzip2's default) compresses best. */
#define WASMOS_BZ2_LEVEL_MIN 1
#define WASMOS_BZ2_LEVEL_DEFAULT 9
#define WASMOS_BZ2_LEVEL_MAX 9

/* wasmos_bz2_decompress_new's `flags`: decode with libbzip2's small-memory
 * algorithm (BZ2_bzDecompressInit's `small`). */
#define WASMOS_BZ2_SMALL 1u

/* What a stream step does with its input (a `mode` argument). */
#define WASMOS_BZ2_RUN 0u /* move what fits; output may stay buffered */
/* Compression: also end the block and emit it, short of the bits of its
 * last partial byte, which the next block or the stream's end completes
 * (libbzip2's BZ_FLUSH does not pad to a byte boundary). */
#define WASMOS_BZ2_FLUSH 1u
#define WASMOS_BZ2_FINISH 2u /* the input is the last: complete the stream */

/* wasmos_bz2_step's answer once the stream has ended. */
#define WASMOS_BZ2_END 1

typedef struct wasmos_bz2_stream wasmos_bz2_stream_t;

/* ---- one-shot ---------------------------------------------------------------
 */

/* The size of an output buffer wasmos_bz2_compress needs for `len` bytes at
 * any level: libbzip2's documented bound, the input plus 1% plus 600 bytes;
 * 0 for a bound above 4 GiB - 1. */
uint32_t wasmos_bz2_bound(uint32_t len);

/* Compresses the `len` bytes at `src` into one bzip2 stream at `level`
 * (WASMOS_BZ2_LEVEL_MIN..WASMOS_BZ2_LEVEL_MAX), written to `dst` (`cap`
 * bytes); its size goes to *out_len. WASMOS_ERR_BZIP2_NO_SPACE when it does
 * not fit. *out_len is 0 on every failure. */
int32_t wasmos_bz2_compress(int32_t level, const uint8_t* src, uint32_t len, uint8_t* dst,
                            uint32_t cap, uint32_t* out_len);

/* Decompresses the bzip2 streams that the `len` bytes at `src` hold -- one
 * or more, back to back (pbzip2, `cat a.bz2 b.bz2`) -- into `dst` (`cap`
 * bytes), their contents in order; the decompressed size goes to *out_len. A
 * byte after a stream begins another when it is 'B'. WASMOS_ERR_BZIP2_DATA,
 * _TRUNCATED and _TRAILING (bytes after the last stream that begin none)
 * name what is wrong with the input and _NO_SPACE a `dst` too short for the
 * result; on any of them *out_len is 0 and the bytes of `dst` are
 * unspecified. An empty input is TRUNCATED. The decoder takes any block size
 * (the memory bound above, without WASMOS_BZ2_SMALL). */
int32_t wasmos_bz2_decompress(const uint8_t* src, uint32_t len, uint8_t* dst, uint32_t cap,
                              uint32_t* out_len);

/* ---- streams ----------------------------------------------------------------
 * A stream compresses one bzip2 stream, or decompresses a sequence of them,
 * across any number of steps, each handing it the caller's next input and
 * output buffers. The library keeps the block and any output that did not
 * fit; the buffers are the caller's and are not kept between steps. */

/* Makes a compressing stream at `level`. */
int32_t wasmos_bz2_compress_new(int32_t level, wasmos_bz2_stream_t** out);

/* Makes a decompressing stream; `flags` is 0 or WASMOS_BZ2_SMALL. */
int32_t wasmos_bz2_decompress_new(uint32_t flags, wasmos_bz2_stream_t** out);

/* Sets the largest block size a decompressing stream accepts to `level`
 * (WASMOS_BZ2_LEVEL_MIN..WASMOS_BZ2_LEVEL_MAX, default WASMOS_BZ2_LEVEL_MAX);
 * a stream whose header asks for more is WASMOS_ERR_BZIP2_TOO_LARGE before
 * the decoder allocates for it, which bounds the stream's memory at the
 * level's share of the figures above. WASMOS_INVAL for a compressing stream,
 * one that already stepped, or a level out of range. */
int32_t wasmos_bz2_set_block_max(wasmos_bz2_stream_t* stream, uint32_t level);

/* Frees a stream, ended or not; NULL is ignored. */
void wasmos_bz2_free(wasmos_bz2_stream_t* stream);

/* Moves the stream forward: it reads at most `len` bytes of `src` and writes
 * at most `cap` bytes to `dst`, and reports how many in *consumed and
 * *produced (both set on every return). Input it did not consume is the
 * caller's to hand again.
 *
 * A compressing stream takes WASMOS_BZ2_RUN, _FLUSH or _FINISH. _FLUSH and
 * _FINISH cover the input of the step that passes them: until a step
 * consumed it all and wrote all the output it makes, every later step hands
 * at least the bytes of it not yet consumed (else WASMOS_INVAL, moving
 * nothing); bytes beyond them are compressed after the flush. Once a step
 * passed WASMOS_BZ2_FINISH, every later step passes it too and hands exactly
 * the covered bytes not yet consumed -- none once they are all consumed (else
 * WASMOS_INVAL, moving nothing). It answers 0 while the stream goes on --
 * with _FLUSH or _FINISH, a step that filled `dst` has more to write -- and
 * WASMOS_BZ2_END once _FINISH wrote the whole stream, its CRC included.
 *
 * A decompressing stream treats _RUN and _FLUSH alike. It answers 0 while
 * the input goes on, and WASMOS_ERR_BZIP2_DATA or _TOO_LARGE for a bad
 * stream. It goes on across streams as wasmos_bz2_decompress does: after a
 * stream's end it answers 0 until the next byte, or a _FINISH step with an
 * empty `src`, decides -- 'B' begins the next stream, any other byte ends the
 * input (WASMOS_BZ2_END, the byte unconsumed), and so does that _FINISH.
 * With _FINISH, a step that consumed all of `src` with room left in `dst`
 * inside a stream answers WASMOS_ERR_BZIP2_TRUNCATED.
 *
 * A step on an ended stream, or on one a step failed, answers what that step
 * answered and moves nothing. Apart from the answers above, a step that moves
 * nothing because `src` is empty or `dst` is full answers 0. */
int32_t wasmos_bz2_step(wasmos_bz2_stream_t* stream, const uint8_t* src, uint32_t len,
                        uint32_t* consumed, uint8_t* dst, uint32_t cap, uint32_t* produced,
                        uint32_t mode);

#endif /* WASMOS_LIBBZ2_H */
