/* audiocodec.h - compressed-audio decoding for audio-service clients
 * (docs/architecture/39-audio.md, "Music").
 *
 * One interface over three decoders: Ogg Vorbis (stb_vorbis, libs/stb), MP3
 * (dr_mp3) and FLAC (dr_flac, both libs/dr_libs). A stream decodes from a
 * file held whole in memory into interleaved signed 16-bit frames at the
 * file's own rate and channel count, which the audio service converts.
 *
 * The data passed to audiocodec_open must stay valid and unchanged until
 * audiocodec_close: the decoders read it in place and never copy it.
 *
 * The library does no I/O and owns no memory of its own. The embedder
 * provides allocation and the libm functions the decoders call
 * (audiocodec_malloc and the audiocodec_<fn> math functions below):
 * src/libaudiocodec/zig/audiocodec.zig for a Zig module, libc for the host
 * unit suite. Decoding is single-threaded; a stream belongs to one thread.
 *
 * Errors are packed WASMOS_ERR_AUDIO_CODEC_* codes (abi/errors.yaml). */
#ifndef WASMOS_AUDIOCODEC_H
#define WASMOS_AUDIOCODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What audiocodec_probe recognises from a file's first bytes. */
#define AUDIOCODEC_NONE 0
#define AUDIOCODEC_VORBIS 1 /* "OggS" */
#define AUDIOCODEC_MP3 2    /* "ID3" tag, or an MPEG audio frame sync */
#define AUDIOCODEC_FLAC 3   /* "fLaC" */

/* The bytes audiocodec_probe needs to tell every format apart. */
#define AUDIOCODEC_PROBE_BYTES 4

typedef struct audiocodec audiocodec_t;

/* The format `data` starts with, or AUDIOCODEC_NONE. Needs the first
 * AUDIOCODEC_PROBE_BYTES bytes; past an ID3v2 tag (MP3, or FLAC some taggers
 * tag), it looks at what follows when `len` covers it, and otherwise takes
 * the tag for MP3. A match is a claim the decoder checks when the stream is
 * opened. */
int audiocodec_probe(const void* data, size_t len);

/* Open a decoder on `len` bytes at `data`. 0 and *out set, or
 * WASMOS_ERR_AUDIO_CODEC_UNKNOWN_FORMAT, _BAD_STREAM, _NO_MEMORY, or
 * _UNSUPPORTED (more than 2 channels, or a rate outside 8000-48000 Hz) with
 * *out left NULL. */
int32_t audiocodec_open(const void* data, size_t len, audiocodec_t** out);

int audiocodec_kind(const audiocodec_t* codec);
uint32_t audiocodec_rate(const audiocodec_t* codec);
uint32_t audiocodec_channels(const audiocodec_t* codec);

/* Decode up to `frames` frames into `out` (frames * channels samples,
 * interleaved). Returns the frames written; fewer than asked only at the end
 * of the stream, and 0 once it is over or the data turns out damaged past
 * the headers (a decoder cannot tell the two apart). The work per call is
 * bounded by `frames` plus at most one compressed packet or frame. */
size_t audiocodec_read(audiocodec_t* codec, int16_t* out, size_t frames);

/* The stream's length in frames, or 0 when it cannot be known. Computed on
 * the first call and kept: Vorbis reads its last page, FLAC its STREAMINFO,
 * MP3 its Xing/Info header or else a scan of the frame headers (no decoding). */
uint64_t audiocodec_length(audiocodec_t* codec);

/* Continue decoding at `frame` (from the start, at the stream's rate); a
 * frame at or past the end leaves the stream at its end. 0, or
 * WASMOS_ERR_AUDIO_CODEC_BAD_STREAM when the decoder cannot find the
 * position (the stream is damaged there), or _NO_MEMORY. The cost is bounded
 * by the stream's structure, never by the distance: Vorbis and FLAC search
 * their pages and frames, and MP3 builds a seek table (a header scan) on its
 * first seek, then decodes at most a few frames from the nearest entry. */
int32_t audiocodec_seek(audiocodec_t* codec, uint64_t frame);

/* Free the decoder. NULL is accepted. */
void audiocodec_close(audiocodec_t* codec);

/* Provided by the embedder. Allocations hold decoder state only (tens to a
 * few hundred KiB per stream); realloc follows C semantics. */
void* audiocodec_malloc(size_t bytes);
void* audiocodec_realloc(void* ptr, size_t bytes);
void audiocodec_free(void* ptr);
double audiocodec_sin(double x);
double audiocodec_cos(double x);
double audiocodec_exp(double x);
double audiocodec_log(double x);
double audiocodec_pow(double x, double y);
double audiocodec_floor(double x);
double audiocodec_ldexp(double x, int exp);

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_AUDIOCODEC_H */
