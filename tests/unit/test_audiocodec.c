/* test_audiocodec.c - libaudiocodec (src/libaudiocodec/audiocodec.c) on the
 * test tones play ships: an Ogg Vorbis tone (523 Hz, 44.1 kHz stereo) and an
 * MP3 tone (587 Hz, 44.1 kHz stereo), both committed, and FLAC tones written
 * by src/utils/play/make_tone_flac.py at build time: 698 Hz at 32 kHz mono,
 * plus a 3-channel and a 96 kHz one the library must refuse. Every tone is a
 * sine at half scale (16384) lasting one second.
 *
 * usage: test_audiocodec <tone.ogg> <tone.mp3> <tone.flac> <3ch.flac> <96k.flac> */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audiocodec.h"
#include "wasmos_status.h"

/* The embedder: libc, with a budget of allocations that succeed before every
 * further one fails (-1: no limit). */
static int g_alloc_budget = -1;

static int alloc_allowed(void) {
    if (g_alloc_budget < 0)
        return 1;
    if (g_alloc_budget == 0)
        return 0;
    g_alloc_budget--;
    return 1;
}
void* audiocodec_malloc(size_t bytes) {
    return alloc_allowed() ? malloc(bytes) : NULL;
}
void* audiocodec_realloc(void* ptr, size_t bytes) {
    return alloc_allowed() ? realloc(ptr, bytes) : NULL;
}
void audiocodec_free(void* ptr) {
    free(ptr);
}
double audiocodec_sin(double x) {
    return sin(x);
}
double audiocodec_cos(double x) {
    return cos(x);
}
double audiocodec_exp(double x) {
    return exp(x);
}
double audiocodec_log(double x) {
    return log(x);
}
double audiocodec_pow(double x, double y) {
    return pow(x, y);
}
double audiocodec_floor(double x) {
    return floor(x);
}
double audiocodec_ldexp(double x, int e) {
    return ldexp(x, e);
}

static int g_failures;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    unsigned char* data;
    size_t len;
} file_t;

static file_t load(const char* path) {
    file_t f = {NULL, 0};
    FILE* fp = fopen(path, "rb");
    long n;
    if (!fp) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(2);
    }
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    f.data = malloc((size_t)n);
    f.len = fread(f.data, 1, (size_t)n, fp);
    fclose(fp);
    return f;
}

/* Decode the whole stream in reads of `chunk` frames; channel 0 goes to
 * *left (caller frees). Fails the test when a read returns more than asked. */
static size_t decode_all(audiocodec_t* c, size_t chunk, int16_t** left) {
    uint32_t ch = audiocodec_channels(c);
    int16_t* buf = malloc(chunk * ch * sizeof(int16_t));
    size_t cap = 1 << 16, total = 0, n;
    *left = malloc(cap * sizeof(int16_t));
    while ((n = audiocodec_read(c, buf, chunk)) > 0) {
        CHECK(n <= chunk, "read returned %zu frames for %zu asked", n, chunk);
        if (total + n > cap) {
            cap = 2 * (total + n);
            *left = realloc(*left, cap * sizeof(int16_t));
        }
        for (size_t i = 0; i < n; i++)
            (*left)[total + i] = buf[i * ch];
        total += n;
    }
    free(buf);
    return total;
}

/* Frequency (zero crossings) and peak over the middle of the tone, away from
 * the encoders' fade-in and tail. */
static void measure(const int16_t* s, size_t n, uint32_t rate, double* hz, int* peak) {
    size_t first = n / 4, last = 3 * n / 4, crossings = 0;
    *peak = 0;
    for (size_t i = first; i < last; i++) {
        if ((s[i] < 0) != (s[i + 1] < 0))
            crossings++;
        if (abs(s[i]) > *peak)
            *peak = abs(s[i]);
    }
    *hz = (double)crossings / 2.0 / ((double)(last - first) / rate);
}

static void check_tone(const char* name, const file_t* f, int kind, uint32_t rate,
                       uint32_t channels, double hz, size_t frames, size_t frames_slack) {
    audiocodec_t* c = NULL;
    int16_t* left = NULL;
    double got_hz;
    int peak;
    int32_t rc = audiocodec_open(f->data, f->len, &c);
    CHECK(rc == 0 && c, "%s: open returned %d", name, rc);
    if (!c)
        return;
    CHECK(audiocodec_kind(c) == kind, "%s: kind %d", name, audiocodec_kind(c));
    CHECK(audiocodec_rate(c) == rate, "%s: rate %u", name, audiocodec_rate(c));
    CHECK(audiocodec_channels(c) == channels, "%s: channels %u", name, audiocodec_channels(c));
    /* An odd read size, so reads end inside the decoders' packets and frames. */
    size_t total = decode_all(c, 333, &left);
    CHECK(total + frames_slack >= frames && total <= frames + frames_slack,
          "%s: %zu frames, expected %zu +- %zu",
          name,
          total,
          frames,
          frames_slack);
    measure(left, total, rate, &got_hz, &peak);
    CHECK(fabs(got_hz - hz) < hz * 0.01, "%s: %.1f Hz, expected %.1f", name, got_hz, hz);
    CHECK(peak > 16384 * 9 / 10 && peak < 16384 * 11 / 10,
          "%s: peak %d, expected ~16384",
          name,
          peak);
    CHECK(audiocodec_read(c, left, 1) == 0, "%s: a read past the end returned frames", name);
    free(left);
    audiocodec_close(c);
}

static void test_probe(void) {
    CHECK(audiocodec_probe("OggS", 4) == AUDIOCODEC_VORBIS, "OggS");
    CHECK(audiocodec_probe("fLaC", 4) == AUDIOCODEC_FLAC, "fLaC");
    CHECK(audiocodec_probe("ID3\x04", 4) == AUDIOCODEC_MP3, "ID3");
    CHECK(audiocodec_probe("\xff\xfb\x90\x00", 4) == AUDIOCODEC_MP3, "MPEG-1 layer III sync");
    CHECK(audiocodec_probe("\xff\xf3\x90\x00", 4) == AUDIOCODEC_MP3, "MPEG-2 layer III sync");
    /* Reserved version (01) and reserved layer (00) are not frames. */
    CHECK(audiocodec_probe("\xff\xeb\x90\x00", 4) == AUDIOCODEC_NONE, "reserved version");
    CHECK(audiocodec_probe("\xff\xf9\x90\x00", 4) == AUDIOCODEC_NONE, "reserved layer");
    CHECK(audiocodec_probe("RIFF", 4) == AUDIOCODEC_NONE, "RIFF");
    CHECK(audiocodec_probe("MThd", 4) == AUDIOCODEC_NONE, "MThd");
    CHECK(audiocodec_probe("Ogg", 3) == AUDIOCODEC_NONE, "short");
}

static void test_refusals(const file_t* ogg, const file_t* flac, const file_t* flac3,
                          const file_t* flac96) {
    audiocodec_t* c = (audiocodec_t*)1;
    unsigned char junk[64];
    int32_t rc;

    rc = audiocodec_open("RIFF....WAVE", 12, &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_UNKNOWN_FORMAT && c == NULL, "RIFF: %d", rc);

    /* The right magic over a damaged header. */
    memset(junk, 0x5A, sizeof(junk));
    memcpy(junk, "OggS", 4);
    rc = audiocodec_open(junk, sizeof(junk), &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_BAD_STREAM && c == NULL, "Ogg junk: %d", rc);
    memcpy(junk, "fLaC", 4);
    rc = audiocodec_open(junk, sizeof(junk), &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_BAD_STREAM && c == NULL, "FLAC junk: %d", rc);
    memcpy(junk, "\xff\xfb\x90\x00", 4);
    memset(junk + 4, 0, sizeof(junk) - 4);
    rc = audiocodec_open(junk, sizeof(junk), &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_BAD_STREAM && c == NULL, "MP3 junk: %d", rc);

    /* Cut inside the headers. */
    rc = audiocodec_open(ogg->data, 40, &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_BAD_STREAM && c == NULL, "truncated Ogg: %d", rc);
    rc = audiocodec_open(flac->data, 20, &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_BAD_STREAM && c == NULL, "truncated FLAC: %d", rc);

    /* Streams that decode, in a layout no client stream takes. */
    rc = audiocodec_open(flac3->data, flac3->len, &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_UNSUPPORTED && c == NULL, "3 channels: %d", rc);
    rc = audiocodec_open(flac96->data, flac96->len, &c);
    CHECK(rc == WASMOS_ERR_AUDIO_CODEC_UNSUPPORTED && c == NULL, "96 kHz: %d", rc);

    audiocodec_close(NULL);
}

/* Whichever allocation fails while a valid stream opens, the open reports
 * NO_MEMORY, never a damaged stream; with enough allocations it succeeds.
 *
 * Regression: review of #521 -- dr_flac returns NULL both for a refused
 * stream and for a failed allocation, and every NULL was reported as
 * BAD_STREAM, so a valid FLAC file opened short of memory read as damaged.
 * The test then failed only the first allocation, which is the library's
 * own, so it could not see which code a decoder's failure produced. */
static void test_no_memory(const char* name, const file_t* f) {
    for (int budget = 0;; budget++) {
        audiocodec_t* c = NULL;
        int32_t rc;
        g_alloc_budget = budget;
        rc = audiocodec_open(f->data, f->len, &c);
        g_alloc_budget = -1;
        if (rc == 0) {
            CHECK(c != NULL, "%s: open succeeded with no decoder", name);
            audiocodec_close(c);
            return;
        }
        CHECK(rc == WASMOS_ERR_AUDIO_CODEC_NO_MEMORY && c == NULL,
              "%s: allocation %d failed, open returned %d",
              name,
              budget + 1,
              rc);
        if (budget > 64) {
            CHECK(0, "%s: still failing after %d allocations", name, budget);
            return;
        }
    }
}

/* An ID3v2 tag in front of FLAC (some taggers write one) leaves it FLAC:
 * the probe looks past a tag it can see whole, and open always does.
 *
 * Regression: review of #521 -- every "ID3" prefix was taken for MP3, so
 * such a FLAC file went to dr_mp3 and was refused as a damaged stream. */
static void test_id3_before_flac(const file_t* flac) {
    /* "ID3", version 4.0, no flags, 20 bytes of padding as a syncsafe size. */
    static const unsigned char tag[10] = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
    size_t len = sizeof(tag) + 20 + flac->len;
    unsigned char* data = calloc(1, len);
    audiocodec_t* c = NULL;
    int32_t rc;
    memcpy(data, tag, sizeof(tag));
    memcpy(data + sizeof(tag) + 20, flac->data, flac->len);
    CHECK(audiocodec_probe(data, len) == AUDIOCODEC_FLAC,
          "probe past the tag: %d",
          audiocodec_probe(data, len));
    CHECK(audiocodec_probe(data, 16) == AUDIOCODEC_MP3, "a tag not seen whole is an MP3 claim");
    rc = audiocodec_open(data, len, &c);
    CHECK(rc == 0 && c && audiocodec_kind(c) == AUDIOCODEC_FLAC && audiocodec_rate(c) == 32000,
          "tagged FLAC: open returned %d",
          rc);
    audiocodec_close(c);
    free(data);
}

/* Decode the whole stream from where it stands into *out (interleaved,
 * caller frees); the frames decoded. */
static size_t decode_rest(audiocodec_t* c, int16_t** out) {
    uint32_t ch = audiocodec_channels(c);
    size_t cap = 1 << 16, total = 0, n;
    *out = malloc(cap * ch * sizeof(int16_t));
    for (;;) {
        if (total + 4096 > cap) {
            cap *= 2;
            *out = realloc(*out, cap * ch * sizeof(int16_t));
        }
        n = audiocodec_read(c, *out + total * ch, 4096);
        if (n == 0)
            return total;
        total += n;
    }
}

/* audiocodec_length reports the decoded length; a seek continues decoding at
 * the frame asked for -- the rest of the stream is exactly the frames after
 * it, and they are the frames a decode from the start produces there (within
 * a lossy decoder's restart error) -- a seek past the end leaves nothing,
 * and a seek back to the start replays everything. */
static void test_seek(const char* name, const file_t* f, size_t frames, int tolerance) {
    audiocodec_t* c = NULL;
    int16_t *whole = NULL, *rest = NULL;
    uint32_t ch;
    size_t total, after, at = frames / 2 + 123, worst = 0;
    int32_t rc = audiocodec_open(f->data, f->len, &c);
    CHECK(rc == 0 && c, "%s: open returned %d", name, rc);
    if (!c)
        return;
    ch = audiocodec_channels(c);
    CHECK(audiocodec_length(c) == frames,
          "%s: length %llu, expected %zu",
          name,
          (unsigned long long)audiocodec_length(c),
          frames);
    total = decode_rest(c, &whole);
    CHECK(total == frames, "%s: %zu frames before seeking", name, total);

    rc = audiocodec_seek(c, at);
    CHECK(rc == 0, "%s: seek to %zu returned %d", name, at, rc);
    after = decode_rest(c, &rest);
    CHECK(after == frames - at,
          "%s: %zu frames after seeking to %zu, expected %zu",
          name,
          after,
          at,
          frames - at);
    for (size_t i = 0; i < after * ch && i < (frames - at) * ch; i++) {
        size_t d = (size_t)abs(rest[i] - whole[at * ch + i]);
        if (d > worst)
            worst = d;
    }
    CHECK(worst <= (size_t)tolerance,
          "%s: after the seek a sample is %zu off the full decode",
          name,
          worst);
    free(rest);

    rc = audiocodec_seek(c, frames + 1000);
    CHECK(rc == 0 && audiocodec_read(c, whole, 16) == 0, "%s: past the end: rc %d", name, rc);
    rc = audiocodec_seek(c, 0);
    after = decode_rest(c, &rest);
    CHECK(rc == 0 && after == frames, "%s: back at the start: rc %d, %zu frames", name, rc, after);
    free(rest);
    free(whole);
    audiocodec_close(c);
}

int main(int argc, char** argv) {
    file_t ogg, mp3, flac, flac3, flac96;
    if (argc != 6) {
        fprintf(stderr, "usage: %s <ogg> <mp3> <flac> <3ch.flac> <96k.flac>\n", argv[0]);
        return 2;
    }
    ogg = load(argv[1]);
    mp3 = load(argv[2]);
    flac = load(argv[3]);
    flac3 = load(argv[4]);
    flac96 = load(argv[5]);

    test_probe();
    /* Every tone decodes to its exact length: Ogg Vorbis records it in the
     * last page's granule position, FLAC in STREAMINFO, and the MP3 tone's
     * LAME header carries the encoder delay and padding dr_mp3 trims. */
    check_tone("ogg", &ogg, AUDIOCODEC_VORBIS, 44100, 2, 523.0, 44100, 0);
    check_tone("mp3", &mp3, AUDIOCODEC_MP3, 44100, 2, 587.0, 44100, 0);
    check_tone("flac", &flac, AUDIOCODEC_FLAC, 32000, 1, 698.0, 32000, 0);
    test_refusals(&ogg, &flac, &flac3, &flac96);
    test_no_memory("ogg", &ogg);
    test_no_memory("mp3", &mp3);
    test_no_memory("flac", &flac);
    test_id3_before_flac(&flac);
    /* FLAC is lossless and restarts exactly. A lossy decoder restarts from
     * an earlier packet or frame and need not match bit for bit. */
    test_seek("ogg", &ogg, 44100, 64);
    test_seek("mp3", &mp3, 44100, 64);
    test_seek("flac", &flac, 32000, 0);

    free(ogg.data);
    free(mp3.data);
    free(flac.data);
    free(flac3.data);
    free(flac96.data);
    if (g_failures) {
        fprintf(stderr, "test_audiocodec: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_audiocodec: ok\n");
    return 0;
}
