/* midi_synth.c - the midi service's synthesizer and sequencer
 * (docs/architecture/39-audio.md, "Music"), over TinySoundFont (tsf.h) and
 * TinyMidiLoader (tml.h) from libs/tinysoundfont.
 *
 * One SoundFont is loaded per service. Every song owns a copy of the
 * synthesizer that shares the font's presets and samples (tsf_copy) and has
 * its own voices and channels, so songs play independently.
 *
 * Time is counted in frames rendered, never in wall time: an event is applied
 * when the song's frame position reaches its time, so a song keeps time with
 * the card that plays its stream however late its frames are rendered.
 *
 * The output depends on the song alone, never on how a caller splits its
 * requests: tsf advances envelopes and modulators in blocks counted from the
 * start of each render call, so the synthesizer is always run in blocks placed
 * by the song's own position -- MIDI_RENDER_BLOCK frames on a fixed grid, cut
 * short at an event's frame -- and frames a caller did not take wait in the
 * song's buffer for its next request.
 *
 * Allocation and math come from the embedder (midi_malloc and friends): the
 * service provides them over its linear memory, the host unit suite over libc.
 * The 8 KiB Zig guest stack rules out tsf_render_short's on-stack float block,
 * so rendering goes through a float buffer the song owns. */

#include "midi_synth.h"

#define TSF_NO_STDIO
#define TML_NO_STDIO
#define TSF_MALLOC midi_malloc
#define TSF_REALLOC midi_realloc
#define TSF_FREE midi_free
#define TML_MALLOC midi_malloc
#define TML_REALLOC midi_realloc
#define TML_FREE midi_free
#define TSF_MEMCPY __builtin_memcpy
#define TSF_MEMSET __builtin_memset
#define TML_MEMCPY __builtin_memcpy
#define TSF_POW midi_pow
#define TSF_POWF midi_powf
#define TSF_EXPF midi_expf
#define TSF_LOG midi_log
#define TSF_TAN midi_tan
#define TSF_LOG10 midi_log10
#define TSF_SQRTF midi_sqrtf
/* tsf.h guards its <math.h> include with TSF_SQRT although it calls
 * TSF_SQRTF; defining both keeps math.h out. */
#define TSF_SQRT midi_sqrtf
#define TSF_IMPLEMENTATION
#define TML_IMPLEMENTATION
/* tsf.h computes offsets by subtracting a null pointer (its TSF_NULL
 * relative presets); the vendored headers are not edited (AGENTS.md). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnull-pointer-subtraction"
#endif
#include "../../../libs/tinysoundfont/tsf.h"
#include "../../../libs/tinysoundfont/tml.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

/* General MIDI's percussion channel (10, counted from 1) plays bank 128. */
#define MIDI_DRUM_CHANNEL 9
#define MIDI_DRUM_BANK 128
/* The block grid of frames tsf renders in, tsf's own effect block size
 * (TSF_RENDER_EFFECTSAMPLEBLOCK): the song's float buffer holds one block. */
#define MIDI_RENDER_BLOCK 64

struct midi_song {
    tsf* synth;
    tml_message* first;
    tml_message* next;
    unsigned long long synth_frame; /* frames the synthesizer has rendered */
    unsigned long long length;      /* the frame of the last event */
    unsigned int rate;
    int loop;
    int finished;     /* past the last event, every voice ended */
    int block_frames; /* frames in `block` */
    int block_taken;  /* of those, handed out */
    float block[MIDI_RENDER_BLOCK * 2];
};

static tsf* g_font;

int midi_font_load(const void* data, int bytes) {
    if (g_font != 0) {
        return 0;
    }
    g_font = tsf_load_memory(data, bytes);
    return g_font != 0 ? 0 : -1;
}

int midi_font_loaded(void) {
    return g_font != 0;
}

/* Channel state a song starts from: General MIDI percussion on channel 10. */
static void song_channels(struct midi_song* s) {
    tsf_channel_set_bank_preset(s->synth, MIDI_DRUM_CHANNEL, MIDI_DRUM_BANK, 0);
}

/* The frame an event plays at: its time in milliseconds at the song's rate. */
static unsigned long long event_frame(const struct midi_song* s, const tml_message* m) {
    return (unsigned long long)m->time * s->rate / 1000u;
}

struct midi_song* midi_song_open(const void* data, int bytes, unsigned int rate) {
    struct midi_song* s;
    tml_message* first;
    if (g_font == 0 || data == 0 || bytes <= 0 || rate == 0) {
        return 0;
    }
    first = tml_load_memory(data, bytes);
    if (first == 0) {
        return 0;
    }
    s = (struct midi_song*)midi_malloc(sizeof(*s));
    if (s == 0) {
        tml_free(first);
        return 0;
    }
    __builtin_memset(s, 0, sizeof(*s));
    s->synth = tsf_copy(g_font);
    if (s->synth == 0) {
        midi_free(s);
        tml_free(first);
        return 0;
    }
    s->first = first;
    s->next = first;
    s->rate = rate;
    for (const tml_message* m = first; m != 0; m = m->next) {
        s->length = event_frame(s, m);
    }
    tsf_set_output(s->synth, TSF_STEREO_INTERLEAVED, (int)rate, 0.0f);
    song_channels(s);
    return s;
}

void midi_song_close(struct midi_song* s) {
    if (s == 0) {
        return;
    }
    tsf_close(s->synth);
    tml_free(s->first);
    midi_free(s);
}

void midi_song_set_loop(struct midi_song* s, int loop) {
    s->loop = loop != 0;
}

static void apply(struct midi_song* s, const tml_message* m) {
    switch (m->type) {
    case TML_PROGRAM_CHANGE:
        tsf_channel_set_presetnumber(
            s->synth, m->channel, m->program, m->channel == MIDI_DRUM_CHANNEL);
        break;
    case TML_NOTE_ON:
        /* A note-on at velocity 0 is a note-off (MIDI 1.0, running status). */
        if (m->velocity == 0) {
            tsf_channel_note_off(s->synth, m->channel, m->key);
        } else {
            tsf_channel_note_on(s->synth, m->channel, m->key, m->velocity / 127.0f);
        }
        break;
    case TML_NOTE_OFF:
        tsf_channel_note_off(s->synth, m->channel, m->key);
        break;
    case TML_PITCH_BEND:
        tsf_channel_set_pitchwheel(s->synth, m->channel, m->pitch_bend);
        break;
    case TML_CONTROL_CHANGE:
        tsf_channel_midi_control(s->synth, m->channel, m->control, m->control_value);
        break;
    default:
        break;
    }
}

void midi_song_rewind(struct midi_song* s) {
    tsf_reset(s->synth);
    song_channels(s);
    s->next = s->first;
    s->synth_frame = 0;
    s->finished = 0;
    s->block_frames = 0;
    s->block_taken = 0;
}

void midi_song_seek(struct midi_song* s, unsigned long long frame) {
    midi_song_rewind(s);
    while (s->next != 0 && event_frame(s, s->next) < frame) {
        const tml_message* m = s->next;
        if (m->type != TML_NOTE_ON && m->type != TML_NOTE_OFF) {
            apply(s, m);
        }
        s->next = m->next;
    }
    s->synth_frame = frame;
    /* Past the last event nothing is left to play, looping or not. */
    s->finished = frame >= s->length && s->next == 0;
}

unsigned long long midi_song_length(const struct midi_song* s) {
    return s->length;
}

void midi_song_release_notes(struct midi_song* s) {
    tsf_note_off_all(s->synth);
}

int midi_song_finished(const struct midi_song* s) {
    return s->finished;
}

unsigned long long midi_song_frame(const struct midi_song* s) {
    return s->synth_frame - (unsigned long long)(s->block_frames - s->block_taken);
}

static short to_s16(float v) {
    if (v >= 1.0f) {
        return 32767;
    }
    if (v <= -1.0f) {
        return -32768;
    }
    return (short)(v * 32767.0f);
}

/* Render the next block into `block`: events due at the synthesizer's
 * position are applied first, and the block ends at the grid or at the next
 * event, whichever comes first. 0 once the song has finished. */
static int next_block(struct midi_song* s) {
    for (;;) {
        while (s->next != 0 && event_frame(s, s->next) <= s->synth_frame) {
            apply(s, s->next);
            s->next = s->next->next;
        }
        unsigned long long n = MIDI_RENDER_BLOCK - (s->synth_frame % MIDI_RENDER_BLOCK);
        if (s->next != 0) {
            unsigned long long until = event_frame(s, s->next) - s->synth_frame;
            if (until < n) {
                n = until;
            }
        } else if (s->loop && s->length > 0) {
            /* The last event is out: start over at once, letting what still
             * sounds ring into the repeat. A song whose every event is at its
             * start has no length to repeat: it plays on like one that does
             * not loop. */
            s->next = s->first;
            s->synth_frame = 0;
            continue;
        } else if (tsf_active_voice_count(s->synth) == 0) {
            return 0;
        }
        tsf_render_float(s->synth, s->block, (int)n, 0);
        s->synth_frame += n;
        return (int)n;
    }
}

int midi_song_render(struct midi_song* s, short* out, int frames) {
    int done = 0;
    while (done < frames && !s->finished) {
        if (s->block_taken == s->block_frames) {
            s->block_frames = next_block(s);
            s->block_taken = 0;
            if (s->block_frames == 0) {
                s->finished = 1;
                break;
            }
        }
        int n = s->block_frames - s->block_taken;
        if (n > frames - done) {
            n = frames - done;
        }
        const float* src = s->block + 2 * s->block_taken;
        for (int i = 0; i < n * 2; ++i) {
            out[2 * done + i] = to_s16(src[i]);
        }
        s->block_taken += n;
        done += n;
    }
    return done;
}
