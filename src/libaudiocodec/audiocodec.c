/* audiocodec.c - the decoders behind audiocodec.h (docs/architecture/39-audio.md,
 * "Music"): stb_vorbis (libs/stb), dr_mp3 and dr_flac (libs/dr_libs), all
 * compiled unmodified into this one translation unit.
 *
 * Allocation and libm come from the embedder (audiocodec.h): the C runtime
 * names the decoders call are redirected to the audiocodec_* functions below,
 * so a Zig module needs no libc and the host unit suite links against its
 * own; qsort and abs, which a Zig module's C headers lack, are defined here.
 * The redirection covers this file only.
 *
 * stb_vorbis allocates from one buffer this file owns (its "alloc buffer"
 * mode): setup tables and per-packet scratch both come from it, so it never
 * uses alloca, whose memory would come from the guest's small shadow stack
 * (8 KiB in a Zig module). The buffer starts at VORBIS_ARENA_MIN and doubles
 * while setup reports VORBIS_outofmem, up to VORBIS_ARENA_MAX.
 *
 * Every allocation the decoders make goes through codec_malloc and
 * codec_realloc, which record a failure for the open in progress: dr_flac
 * answers NULL both for a stream it refuses and for memory it could not get,
 * and the record tells the two apart. */

#include "audiocodec.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../abi/generated/c/wasmos_status.h"

/* Arena sizes sit VORBIS_ARENA_SLACK below a power of two, so an embedder
 * that adds a small header and rounds up to power-of-two classes (Zig's wasm
 * allocator) keeps each one in its class instead of doubling it. */
#define VORBIS_ARENA_SLACK 256u
#define VORBIS_ARENA_MIN (256u * 1024u)
#define VORBIS_ARENA_MAX (4u * 1024u * 1024u)

/* Seek table entries for an MP3 stream (dr_mp3 spreads them evenly): with
 * 256, a seek decodes from at most 1/256 of the stream before its target. */
#define MP3_SEEK_POINTS 256u

/* The rates and channel counts an audio-service client stream takes
 * (src/services/audio/mix.zig). */
#define CODEC_MIN_RATE 8000u
#define CODEC_MAX_RATE 48000u
#define CODEC_MAX_CHANNELS 2u

/* qsort for stb_vorbis's setup (codebook and floor tables): a heap sort, so
 * the cost stays O(n log n) for codebooks of thousands of entries. */
static void codec_swap(unsigned char* a, unsigned char* b, size_t size) {
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

static void codec_sift(unsigned char* base, size_t root, size_t count, size_t size,
                       int (*cmp)(const void*, const void*)) {
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= count)
            return;
        if (child + 1 < count && cmp(base + child * size, base + (child + 1) * size) < 0)
            child++;
        if (cmp(base + root * size, base + child * size) >= 0)
            return;
        codec_swap(base + root * size, base + child * size, size);
        root = child;
    }
}

static void audiocodec_qsort(void* items, size_t count, size_t size,
                             int (*cmp)(const void*, const void*)) {
    unsigned char* base = (unsigned char*)items;
    if (count < 2)
        return;
    for (size_t i = count / 2; i-- > 0;)
        codec_sift(base, i, count, size, cmp);
    for (size_t end = count - 1; end > 0; end--) {
        codec_swap(base, base + end * size, size);
        codec_sift(base, 0, end, size, cmp);
    }
}

/* abs for stb_vorbis's floor decoding: a Zig module's <stdlib.h> declares
 * allocation and strtol only. */
static int audiocodec_abs(int x) {
    return x < 0 ? -x : x;
}

/* Set when an allocation failed during the open in progress. Opening and
 * decoding are single-threaded (audiocodec.h). */
static int g_alloc_failed;

static void* codec_malloc(size_t bytes) {
    void* p = audiocodec_malloc(bytes);
    if (!p)
        g_alloc_failed = 1;
    return p;
}

static void* codec_realloc(void* ptr, size_t bytes) {
    void* p = audiocodec_realloc(ptr, bytes);
    if (!p && bytes)
        g_alloc_failed = 1;
    return p;
}

#define malloc(n) codec_malloc(n)
#define realloc(p, n) codec_realloc(p, n)
#define free(p) audiocodec_free(p)
#define qsort audiocodec_qsort
#define abs audiocodec_abs
#define sin audiocodec_sin
#define cos audiocodec_cos
#define exp audiocodec_exp
#define log audiocodec_log
#define pow audiocodec_pow
#define floor audiocodec_floor
#define ldexp audiocodec_ldexp
/* Never reached: every stb_vorbis stream has an alloc buffer. Linux's libc
 * declares alloca through <alloca.h>, which stb_vorbis includes itself. */
#if !defined(__linux__) && !defined(alloca)
#define alloca(n) __builtin_alloca(n)
#endif

#define STB_VORBIS_NO_STDIO 1
#define STB_VORBIS_NO_PUSHDATA_API 1
/* stb_vorbis range-checks a seek by comparing pointers past its buffer. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wtautological-compare"
#pragma clang diagnostic ignored "-Wtautological-pointer-compare"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#endif
/* stb_vorbis ships as a single .c file meant to be included. */
#include "../../libs/stb/stb_vorbis.c" // NOLINT(bugprone-suspicious-include)
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define DRMP3_MALLOC(n) codec_malloc(n)
#define DRMP3_REALLOC(p, n) codec_realloc(p, n)
#define DRMP3_FREE(p) audiocodec_free(p)
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#define DR_MP3_NO_SIMD
#include "../../libs/dr_libs/dr_mp3.h"

#define DRFLAC_MALLOC(n) codec_malloc(n)
#define DRFLAC_REALLOC(p, n) codec_realloc(p, n)
#define DRFLAC_FREE(p) audiocodec_free(p)
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_SIMD
/* Ogg-encapsulated FLAC also starts "OggS"; that prefix means Vorbis here. */
#define DR_FLAC_NO_OGG
#include "../../libs/dr_libs/dr_flac.h"

struct audiocodec {
    int kind;
    uint32_t rate;
    uint32_t channels;
    stb_vorbis* vorbis;
    char* vorbis_arena;
    drmp3 mp3;
    drmp3_seek_point* mp3_seek_points;
    drflac* flac;
    uint64_t length;
    int length_known;
    int ended; /* a seek put the stream at its end; reads return 0 */
};

/* The bytes an ID3v2 tag at `b` occupies (its 10-byte header, the size its
 * syncsafe field gives, and a 10-byte footer when flagged), or 0 when `b`
 * does not start with one. ID3v2.4 section 3.1. */
static size_t id3_tag_bytes(const unsigned char* b, size_t len) {
    size_t size;
    if (len < 10 || b[0] != 'I' || b[1] != 'D' || b[2] != '3')
        return 0;
    if ((b[6] | b[7] | b[8] | b[9]) & 0x80)
        return 0;
    size = ((size_t)b[6] << 21) | ((size_t)b[7] << 14) | ((size_t)b[8] << 7) | b[9];
    return 10 + size + ((b[5] & 0x10) ? 10 : 0);
}

int audiocodec_probe(const void* data, size_t len) {
    const unsigned char* b = (const unsigned char*)data;
    size_t tag;
    if (len < AUDIOCODEC_PROBE_BYTES)
        return AUDIOCODEC_NONE;
    if (b[0] == 'O' && b[1] == 'g' && b[2] == 'g' && b[3] == 'S')
        return AUDIOCODEC_VORBIS;
    if (b[0] == 'f' && b[1] == 'L' && b[2] == 'a' && b[3] == 'C')
        return AUDIOCODEC_FLAC;
    /* A tag precedes MP3 audio, and some taggers put one before FLAC (which
     * dr_flac skips). What follows decides when it is in reach; otherwise
     * the tag is a claim of MP3. */
    tag = id3_tag_bytes(b, len);
    if (tag && len >= tag + 4) {
        const unsigned char* a = b + tag;
        if (a[0] == 'f' && a[1] == 'L' && a[2] == 'a' && a[3] == 'C')
            return AUDIOCODEC_FLAC;
        return AUDIOCODEC_MP3;
    }
    if (b[0] == 'I' && b[1] == 'D' && b[2] == '3')
        return AUDIOCODEC_MP3;
    /* An MPEG audio frame header: 11 sync bits, a version other than the
     * reserved 01, a layer other than the reserved 00. */
    if (b[0] == 0xFF && (b[1] & 0xE0) == 0xE0 && (b[1] & 0x18) != 0x08 && (b[1] & 0x06) != 0)
        return AUDIOCODEC_MP3;
    return AUDIOCODEC_NONE;
}

static int32_t open_vorbis(audiocodec_t* c, const void* data, size_t len) {
    if (len > INT_MAX)
        return WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
    for (unsigned size = VORBIS_ARENA_MIN; size <= VORBIS_ARENA_MAX; size *= 2) {
        stb_vorbis_alloc arena;
        int error = 0;
        c->vorbis_arena = (char*)codec_malloc(size - VORBIS_ARENA_SLACK);
        if (!c->vorbis_arena)
            return WASMOS_ERR_AUDIO_CODEC_NO_MEMORY;
        arena.alloc_buffer = c->vorbis_arena;
        arena.alloc_buffer_length_in_bytes = (int)(size - VORBIS_ARENA_SLACK);
        c->vorbis = stb_vorbis_open_memory((const unsigned char*)data, (int)len, &error, &arena);
        if (c->vorbis) {
            stb_vorbis_info info = stb_vorbis_get_info(c->vorbis);
            c->rate = info.sample_rate;
            c->channels = (uint32_t)info.channels;
            return 0;
        }
        audiocodec_free(c->vorbis_arena);
        c->vorbis_arena = NULL;
        if (error != VORBIS_outofmem)
            return WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
    }
    return WASMOS_ERR_AUDIO_CODEC_NO_MEMORY;
}

int32_t audiocodec_open(const void* data, size_t len, audiocodec_t** out) {
    audiocodec_t* c;
    int32_t rc = 0;
    int kind = audiocodec_probe(data, len);
    *out = NULL;
    if (kind == AUDIOCODEC_NONE)
        return WASMOS_ERR_AUDIO_CODEC_UNKNOWN_FORMAT;
    g_alloc_failed = 0;
    c = (audiocodec_t*)codec_malloc(sizeof(*c));
    if (!c)
        return WASMOS_ERR_AUDIO_CODEC_NO_MEMORY;
    memset(c, 0, sizeof(*c));
    c->kind = kind;
    if (kind == AUDIOCODEC_VORBIS) {
        rc = open_vorbis(c, data, len);
    } else if (kind == AUDIOCODEC_MP3) {
        if (drmp3_init_memory(&c->mp3, data, len, NULL)) {
            c->rate = c->mp3.sampleRate;
            c->channels = c->mp3.channels;
        } else {
            rc = g_alloc_failed ? WASMOS_ERR_AUDIO_CODEC_NO_MEMORY
                                : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
            c->kind = AUDIOCODEC_NONE;
        }
    } else {
        c->flac = drflac_open_memory(data, len, NULL);
        if (c->flac) {
            c->rate = c->flac->sampleRate;
            c->channels = c->flac->channels;
        } else {
            rc = g_alloc_failed ? WASMOS_ERR_AUDIO_CODEC_NO_MEMORY
                                : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
        }
    }
    if (rc == 0 && (c->channels == 0 || c->channels > CODEC_MAX_CHANNELS ||
                    c->rate < CODEC_MIN_RATE || c->rate > CODEC_MAX_RATE))
        rc = WASMOS_ERR_AUDIO_CODEC_UNSUPPORTED;
    if (rc != 0) {
        audiocodec_close(c);
        return rc;
    }
    *out = c;
    return 0;
}

int audiocodec_kind(const audiocodec_t* codec) {
    return codec->kind;
}

uint32_t audiocodec_rate(const audiocodec_t* codec) {
    return codec->rate;
}

uint32_t audiocodec_channels(const audiocodec_t* codec) {
    return codec->channels;
}

size_t audiocodec_read(audiocodec_t* codec, int16_t* out, size_t frames) {
    if (frames == 0 || codec->ended)
        return 0;
    switch (codec->kind) {
    case AUDIOCODEC_VORBIS: {
        int shorts =
            (frames * codec->channels > INT_MAX) ? INT_MAX : (int)(frames * codec->channels);
        int n = stb_vorbis_get_samples_short_interleaved(
            codec->vorbis, (int)codec->channels, out, shorts);
        return n > 0 ? (size_t)n : 0;
    }
    case AUDIOCODEC_MP3:
        return (size_t)drmp3_read_pcm_frames_s16(&codec->mp3, frames, out);
    case AUDIOCODEC_FLAC:
        return (size_t)drflac_read_pcm_frames_s16(codec->flac, frames, out);
    default:
        return 0;
    }
}

uint64_t audiocodec_length(audiocodec_t* codec) {
    if (codec->length_known)
        return codec->length;
    switch (codec->kind) {
    case AUDIOCODEC_VORBIS:
        codec->length = stb_vorbis_stream_length_in_samples(codec->vorbis);
        break;
    case AUDIOCODEC_MP3:
        codec->length = drmp3_get_pcm_frame_count(&codec->mp3);
        break;
    case AUDIOCODEC_FLAC:
        codec->length = codec->flac->totalPCMFrameCount;
        break;
    default:
        codec->length = 0;
        break;
    }
    codec->length_known = 1;
    return codec->length;
}

static int32_t seek_mp3(audiocodec_t* codec, uint64_t frame) {
    if (!codec->mp3_seek_points) {
        drmp3_uint32 count = MP3_SEEK_POINTS;
        g_alloc_failed = 0;
        codec->mp3_seek_points =
            (drmp3_seek_point*)codec_malloc(MP3_SEEK_POINTS * sizeof(drmp3_seek_point));
        if (!codec->mp3_seek_points)
            return WASMOS_ERR_AUDIO_CODEC_NO_MEMORY;
        /* The scan leaves the decoder at the start; the seek below moves it. */
        if (!drmp3_calculate_seek_points(&codec->mp3, &count, codec->mp3_seek_points) ||
            !drmp3_bind_seek_table(&codec->mp3, count, codec->mp3_seek_points)) {
            /* No table: the next seek builds one again rather than falling
             * back to dr_mp3's decode from the start. */
            (void)drmp3_bind_seek_table(&codec->mp3, 0, NULL);
            audiocodec_free(codec->mp3_seek_points);
            codec->mp3_seek_points = NULL;
            return g_alloc_failed ? WASMOS_ERR_AUDIO_CODEC_NO_MEMORY
                                  : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
        }
    }
    return drmp3_seek_to_pcm_frame(&codec->mp3, frame) ? 0 : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
}

int32_t audiocodec_seek(audiocodec_t* codec, uint64_t frame) {
    uint64_t length = audiocodec_length(codec);
    codec->ended = length && frame >= length;
    if (codec->ended)
        return 0;
    switch (codec->kind) {
    case AUDIOCODEC_VORBIS:
        if (frame > UINT32_MAX)
            return WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
        return stb_vorbis_seek(codec->vorbis, (unsigned int)frame)
                   ? 0
                   : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
    case AUDIOCODEC_MP3:
        return seek_mp3(codec, frame);
    case AUDIOCODEC_FLAC:
        return drflac_seek_to_pcm_frame(codec->flac, frame) ? 0 : WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
    default:
        return WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
    }
}

void audiocodec_close(audiocodec_t* codec) {
    if (!codec)
        return;
    if (codec->vorbis)
        stb_vorbis_close(codec->vorbis);
    if (codec->vorbis_arena)
        audiocodec_free(codec->vorbis_arena);
    if (codec->kind == AUDIOCODEC_MP3)
        drmp3_uninit(&codec->mp3);
    if (codec->mp3_seek_points)
        audiocodec_free(codec->mp3_seek_points);
    if (codec->flac)
        drflac_close(codec->flac);
    audiocodec_free(codec);
}
