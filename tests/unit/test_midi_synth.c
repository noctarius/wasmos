/* test_midi_synth.c - the midi service's synthesizer and sequencer
 * (src/services/midi/midi_synth.c) against TinySoundFont's own test font
 * (libs/tinysoundfont/examples/florestan-subset.sf2, path in MIDI_TEST_FONT).
 *
 * The song is a Standard MIDI File built here, so every event's frame is
 * known: at 480 ticks a quarter and the default 120 bpm a tick is 1/960 s,
 * and at 48 kHz an event at tick t plays at frame 50 * t. */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "midi_synth.h"

void* midi_malloc(size_t bytes) {
    return malloc(bytes);
}
void* midi_realloc(void* ptr, size_t bytes) {
    return realloc(ptr, bytes);
}
void midi_free(void* ptr) {
    free(ptr);
}
double midi_pow(double x, double y) {
    return pow(x, y);
}
float midi_powf(float x, float y) {
    return powf(x, y);
}
float midi_expf(float x) {
    return expf(x);
}
double midi_log(double x) {
    return log(x);
}
double midi_tan(double x) {
    return tan(x);
}
double midi_log10(double x) {
    return log10(x);
}
float midi_sqrtf(float x) {
    return sqrtf(x);
}

#define RATE 48000u
#define PAN_FLUTE 75
#define FRAMES_PER_TICK 50u
/* Not M_PI: strict C11 (glibc) does not declare it. */
#define PI 3.14159265358979323846

static int g_failures;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

/* A format-0 file: one track of (delta ticks, status, data1, data2) events. */
typedef struct {
    uint32_t delta;
    uint8_t status, a, b;
} event_t;

static size_t put_varlen(uint8_t* p, uint32_t v) {
    uint8_t tmp[4];
    size_t n = 0;
    do {
        tmp[n++] = (uint8_t)(v & 0x7f);
        v >>= 7;
    } while (v);
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)(tmp[n - 1 - i] | (i + 1 < n ? 0x80 : 0));
    }
    return n;
}

static size_t build_song(uint8_t* out, const event_t* ev, size_t count) {
    uint8_t track[512];
    size_t t = 0;
    for (size_t i = 0; i < count; ++i) {
        t += put_varlen(track + t, ev[i].delta);
        track[t++] = ev[i].status;
        track[t++] = ev[i].a;
        if ((ev[i].status & 0xf0) != 0xc0) {
            track[t++] = ev[i].b;
        }
    }
    /* End of track. */
    track[t++] = 0;
    track[t++] = 0xff;
    track[t++] = 0x2f;
    track[t++] = 0;
    static const uint8_t head[] = {'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, 0x01, 0xe0};
    size_t n = 0;
    memcpy(out, head, sizeof(head));
    n += sizeof(head);
    memcpy(out + n, "MTrk", 4);
    n += 4;
    out[n++] = (uint8_t)(t >> 24);
    out[n++] = (uint8_t)(t >> 16);
    out[n++] = (uint8_t)(t >> 8);
    out[n++] = (uint8_t)t;
    memcpy(out + n, track, t);
    return n + t;
}

/* Pan flute: A4 (69) for ticks 0-96, A5 (81) for ticks 960-1056 -- the second
 * note starts at frame 48000, one second in, after the first has died away. */
static const event_t TWO_NOTES[] = {
    {0, 0xc0, PAN_FLUTE, 0},
    {0, 0x90, 69, 100},
    {96, 0x80, 69, 0},
    {864, 0x90, 81, 100},
    {96, 0x80, 81, 0},
};

static uint8_t g_song[1024];
static size_t g_song_bytes;

static int load_font(void) {
    FILE* f = fopen(MIDI_TEST_FONT, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", MIDI_TEST_FONT);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    void* data = malloc((size_t)size);
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(data);
        return -1;
    }
    fclose(f);
    int rc = midi_font_load(data, (int)size);
    /* The font is copied: the file's bytes may go. */
    free(data);
    return rc;
}

static int peak(const short* pcm, size_t from, size_t to) {
    int m = 0;
    for (size_t i = from; i < to; ++i) {
        int l = abs(pcm[2 * i]);
        if (l > m) {
            m = l;
        }
    }
    return m;
}

/* The left channel's energy at `hz` over [from, to) (Goertzel). */
static double energy_at(const short* pcm, size_t from, size_t to, double hz) {
    double k = 2.0 * cos(2.0 * PI * hz / RATE), s1 = 0, s2 = 0;
    for (size_t i = from; i < to; ++i) {
        double s0 = pcm[2 * i] + k * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - k * s1 * s2;
}

/* The note at `hz` is there and in tune: more energy at it than a semitone
 * either side. */
static int in_tune(const short* pcm, size_t from, size_t to, double hz) {
    double at = energy_at(pcm, from, to, hz);
    double semitone = pow(2.0, 1.0 / 12.0);
    return at > 4.0 * energy_at(pcm, from, to, hz * semitone) &&
           at > 4.0 * energy_at(pcm, from, to, hz / semitone);
}

#define SONG_FRAMES 60000u

static void test_notes_play_on_their_frames_at_their_pitch(void) {
    struct midi_song* s = midi_song_open(g_song, (int)g_song_bytes, RATE);
    CHECK(s != NULL, "song did not open");
    if (!s) {
        return;
    }
    short* pcm = calloc(SONG_FRAMES * 2, sizeof(short));
    int got = midi_song_render(s, pcm, (int)SONG_FRAMES);
    CHECK(got > 50000, "rendered only %d frames", got);
    /* The first note sounds from frame 0; it has died away before the
     * second, which starts exactly at frame 48000. */
    CHECK(peak(pcm, 0, 2400) > 1000, "first note silent (peak %d)", peak(pcm, 0, 2400));
    CHECK(peak(pcm, 47000, 48000) < 50,
          "silence before the second note holds %d",
          peak(pcm, 47000, 48000));
    CHECK(pcm[2 * 47999] == 0 && pcm[2 * 47999 + 1] == 0, "frame 47999 is not silent");
    CHECK(peak(pcm, 48000, 48480) > 1000, "second note silent (peak %d)", peak(pcm, 48000, 48480));
    /* A4 = 440 Hz, then A5 = 880 Hz. */
    CHECK(in_tune(pcm, 480, 4320, 440.0), "first note is not A4");
    CHECK(in_tune(pcm, 48480, 52320, 880.0), "second note is not A5");
    CHECK(!in_tune(pcm, 48480, 52320, 440.0), "second note is A4");
    free(pcm);
    midi_song_close(s);
}

static void test_rendering_in_pieces_matches_rendering_at_once(void) {
    struct midi_song* whole = midi_song_open(g_song, (int)g_song_bytes, RATE);
    struct midi_song* parts = midi_song_open(g_song, (int)g_song_bytes, RATE);
    CHECK(whole && parts, "songs did not open");
    if (!whole || !parts) {
        return;
    }
    short* a = calloc(SONG_FRAMES * 2, sizeof(short));
    short* b = calloc(SONG_FRAMES * 2, sizeof(short));
    int na = midi_song_render(whole, a, (int)SONG_FRAMES);
    int nb = 0;
    while (nb < (int)SONG_FRAMES) {
        int want = (int)SONG_FRAMES - nb < 37 ? (int)SONG_FRAMES - nb : 37;
        int n = midi_song_render(parts, b + 2 * nb, want);
        nb += n;
        if (n < want) {
            break;
        }
    }
    CHECK(na == nb, "at once %d frames, in pieces %d", na, nb);
    CHECK(memcmp(a, b, (size_t)na * 2 * sizeof(short)) == 0, "the outputs differ");
    free(a);
    free(b);
    midi_song_close(whole);
    midi_song_close(parts);
}

static void test_a_song_finishes_unless_it_loops(void) {
    short* pcm = calloc(4096 * 2, sizeof(short));
    struct midi_song* s = midi_song_open(g_song, (int)g_song_bytes, RATE);
    CHECK(s != NULL, "song did not open");
    if (!s) {
        free(pcm);
        return;
    }
    int total = 0;
    for (int i = 0; i < 100 && !midi_song_finished(s); ++i) {
        total += midi_song_render(s, pcm, 4096);
    }
    CHECK(midi_song_finished(s), "song never finished");
    CHECK(total >= 52800, "song finished after %d frames, before its last event", total);
    CHECK(midi_song_render(s, pcm, 4096) == 0, "a finished song still renders");

    midi_song_rewind(s);
    CHECK(!midi_song_finished(s), "rewound song still finished");
    CHECK(midi_song_frame(s) == 0, "rewound song at frame %llu", midi_song_frame(s));
    midi_song_set_loop(s, 1);
    total = 0;
    for (int i = 0; i < 100; ++i) {
        total += midi_song_render(s, pcm, 4096);
    }
    CHECK(total == 409600, "looping song rendered %d of 409600 frames", total);
    CHECK(!midi_song_finished(s), "looping song finished");
    CHECK(midi_song_frame(s) < 52800, "loop did not start over (frame %llu)", midi_song_frame(s));
    free(pcm);
    midi_song_close(s);
}

/* A held note at the very start and nothing after it: the song has no length
 * to repeat.
 *
 * Regression: #494 review -- a looping song whose every event is at its start
 * restarted after every 64-frame block and applied its note-on again each
 * time: thousands of voices within a second, in the one service every client
 * shares. */
static const event_t ONE_HELD_NOTE[] = {
    {0, 0xc0, PAN_FLUTE, 0},
    {0, 0x90, 69, 100},
};

static void test_a_song_with_no_length_does_not_loop(void) {
    uint8_t song[256];
    size_t bytes =
        build_song(song, ONE_HELD_NOTE, sizeof(ONE_HELD_NOTE) / sizeof(ONE_HELD_NOTE[0]));
    struct midi_song* s = midi_song_open(song, (int)bytes, RATE);
    CHECK(s != NULL, "song did not open");
    if (!s) {
        return;
    }
    midi_song_set_loop(s, 1);
    short* pcm = calloc(8192 * 2, sizeof(short));
    int got = midi_song_render(s, pcm, 8192);
    /* The note sounds on, held, and the song plays forward: its position
     * counts every frame rather than starting over each block. */
    CHECK(got == 8192, "rendered %d of 8192 frames", got);
    CHECK(midi_song_frame(s) == 8192, "the song restarted: at frame %llu", midi_song_frame(s));
    free(pcm);
    midi_song_close(s);
}

static void test_not_a_midi_file_is_refused(void) {
    static const uint8_t junk[] = "RIFF....WAVEfmt ";
    CHECK(midi_song_open(junk, (int)sizeof(junk), RATE) == NULL, "junk opened as a song");
}

/* A seek replays the events before its frame without their notes: the song
 * continues as it would have, so after seeking to frame 24000 (between the
 * two notes) the second note plays exactly as in a render from the start --
 * which needs the pan-flute program change at frame 0 to have been applied.
 * The position is the frame sought; a seek past the end finishes the song. */
static void test_a_seek_plays_on_as_from_the_start(void) {
    struct midi_song* whole = midi_song_open(g_song, (int)g_song_bytes, RATE);
    struct midi_song* sought = midi_song_open(g_song, (int)g_song_bytes, RATE);
    CHECK(whole && sought, "songs did not open");
    if (!whole || !sought) {
        return;
    }
    CHECK(
        midi_song_length(whole) == 1056u * FRAMES_PER_TICK, "length %llu", midi_song_length(whole));
    short* a = calloc(SONG_FRAMES * 2, sizeof(short));
    short* b = calloc(SONG_FRAMES * 2, sizeof(short));
    int na = midi_song_render(whole, a, (int)SONG_FRAMES);
    midi_song_seek(sought, 24000);
    CHECK(
        midi_song_frame(sought) == 24000, "position %llu after the seek", midi_song_frame(sought));
    int nb = midi_song_render(sought, b, (int)SONG_FRAMES - 24000);
    CHECK(nb == na - 24000, "after the seek %d frames, from the start %d", nb, na);
    CHECK(peak(b, 0, 24000) == 0,
          "the first note sounds after seeking past its start (peak %d)",
          peak(b, 0, 24000));
    CHECK(nb > 24000 &&
              memcmp(a + 2 * 48000, b + 2 * 24000, (size_t)(nb - 24000) * 2 * sizeof(short)) == 0,
          "the second note differs from a render from the start");

    midi_song_seek(sought, midi_song_length(sought) + 1);
    CHECK(midi_song_render(sought, b, 64) == 0 && midi_song_finished(sought),
          "a seek past the end left something to play");
    midi_song_seek(sought, 0);
    CHECK(midi_song_render(sought, b, (int)SONG_FRAMES) == na,
          "a seek to the start did not replay");
    CHECK(memcmp(a, b, (size_t)na * 2 * sizeof(short)) == 0, "the replay differs");
    free(a);
    free(b);
    midi_song_close(whole);
    midi_song_close(sought);
}

int main(void) {
    g_song_bytes = build_song(g_song, TWO_NOTES, sizeof(TWO_NOTES) / sizeof(TWO_NOTES[0]));
    if (load_font() != 0 || !midi_font_loaded()) {
        fprintf(stderr, "test_midi_synth: the test font did not load\n");
        return 1;
    }
    test_notes_play_on_their_frames_at_their_pitch();
    test_rendering_in_pieces_matches_rendering_at_once();
    test_a_song_finishes_unless_it_loops();
    test_a_song_with_no_length_does_not_loop();
    test_not_a_midi_file_is_refused();
    test_a_seek_plays_on_as_from_the_start();
    if (g_failures) {
        fprintf(stderr, "test_midi_synth: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_midi_synth: ok\n");
    return 0;
}
