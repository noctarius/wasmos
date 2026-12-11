/* midi_synth.h - the midi service's synthesizer and sequencer
 * (midi_synth.c). Output is S16 stereo interleaved at the song's rate. */
#ifndef WASMOS_MIDI_SYNTH_H
#define WASMOS_MIDI_SYNTH_H

#include <stddef.h>

struct midi_song;

/* Provided by the embedder: the service over its linear memory, the host
 * suite over libc. */
void* midi_malloc(size_t bytes);
void* midi_realloc(void* ptr, size_t bytes);
void midi_free(void* ptr);
double midi_pow(double x, double y);
float midi_powf(float x, float y);
float midi_expf(float x);
double midi_log(double x);
double midi_tan(double x);
double midi_log10(double x);
float midi_sqrtf(float x);

/* Load the SoundFont from `bytes` of `data`, once; later calls succeed without
 * loading again. The font's samples are copied (as float); `data` may be freed
 * after. 0, or -1 when it is not a SoundFont or memory runs out. */
int midi_font_load(const void* data, int bytes);
int midi_font_loaded(void);

/* Parse a Standard MIDI File into a song rendered at `rate` frames a second.
 * `data` may be freed after. NULL when no font is loaded, the data is not a
 * MIDI file, or memory runs out. */
struct midi_song* midi_song_open(const void* data, int bytes, unsigned int rate);
void midi_song_close(struct midi_song* s);

/* A looping song starts over at its last event instead of finishing. */
void midi_song_set_loop(struct midi_song* s, int loop);

/* Back to the start: every voice stops at once, channels reset. */
void midi_song_rewind(struct midi_song* s);

/* Continue at song frame `frame`: every voice stops, channels reset, and the
 * events before `frame` are applied again without their notes -- program,
 * controller and pitch-bend changes take effect, a note that started earlier
 * does not sound -- so the song plays on from there as it would have. A
 * frame at or past the song's length leaves it finished. */
void midi_song_seek(struct midi_song* s, unsigned long long frame);
/* The frame of the song's last event: its length without the release of its
 * last notes. */
unsigned long long midi_song_length(const struct midi_song* s);
/* Release every sounding note (they fade by their envelopes). */
void midi_song_release_notes(struct midi_song* s);

/* Render up to `frames` frames into `out` (2 * frames samples) and advance the
 * song by them; returns the frames rendered, fewer only once the song has
 * finished. */
int midi_song_render(struct midi_song* s, short* out, int frames);

/* The song played its last event and every voice has ended. */
int midi_song_finished(const struct midi_song* s);

/* The song position of the next frame `midi_song_render` hands out: frames
 * since the start, or since the last rewind or loop. */
unsigned long long midi_song_frame(const struct midi_song* s);

#endif
