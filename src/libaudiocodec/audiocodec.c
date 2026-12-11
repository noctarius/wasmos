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
 * while setup reports VORBIS_outofmem, up to VORBIS_ARENA_MAX. */

#include "audiocodec.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../abi/generated/c/wasmos_status.h"

#define VORBIS_ARENA_MIN (256u * 1024u)
#define VORBIS_ARENA_MAX (4u * 1024u * 1024u)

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

#define malloc(n) audiocodec_malloc(n)
#define realloc(p, n) audiocodec_realloc(p, n)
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

#define DRMP3_MALLOC(n) audiocodec_malloc(n)
#define DRMP3_REALLOC(p, n) audiocodec_realloc(p, n)
#define DRMP3_FREE(p) audiocodec_free(p)
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#define DR_MP3_NO_SIMD
#include "../../libs/dr_libs/dr_mp3.h"

#define DRFLAC_MALLOC(n) audiocodec_malloc(n)
#define DRFLAC_REALLOC(p, n) audiocodec_realloc(p, n)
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
    drflac* flac;
};

int audiocodec_probe(const void* data, size_t len) {
    const unsigned char* b = (const unsigned char*)data;
    if (len < AUDIOCODEC_PROBE_BYTES)
        return AUDIOCODEC_NONE;
    if (b[0] == 'O' && b[1] == 'g' && b[2] == 'g' && b[3] == 'S')
        return AUDIOCODEC_VORBIS;
    if (b[0] == 'f' && b[1] == 'L' && b[2] == 'a' && b[3] == 'C')
        return AUDIOCODEC_FLAC;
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
        c->vorbis_arena = (char*)audiocodec_malloc(size);
        if (!c->vorbis_arena)
            return WASMOS_ERR_AUDIO_CODEC_NO_MEMORY;
        arena.alloc_buffer = c->vorbis_arena;
        arena.alloc_buffer_length_in_bytes = (int)size;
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
    c = (audiocodec_t*)audiocodec_malloc(sizeof(*c));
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
            rc = WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
            c->kind = AUDIOCODEC_NONE;
        }
    } else {
        c->flac = drflac_open_memory(data, len, NULL);
        if (c->flac) {
            c->rate = c->flac->sampleRate;
            c->channels = c->flac->channels;
        } else {
            rc = WASMOS_ERR_AUDIO_CODEC_BAD_STREAM;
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
    if (frames == 0)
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

void audiocodec_close(audiocodec_t* codec) {
    if (!codec)
        return;
    if (codec->vorbis)
        stb_vorbis_close(codec->vorbis);
    if (codec->vorbis_arena)
        audiocodec_free(codec->vorbis_arena);
    if (codec->kind == AUDIOCODEC_MP3)
        drmp3_uninit(&codec->mp3);
    if (codec->flac)
        drflac_close(codec->flac);
    audiocodec_free(codec);
}
