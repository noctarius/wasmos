/* doom_sound.h - what doom_sound.c shares with the OPL music backend
 * (doom_opl.c): the audio streams the port opens, and the hooks that tie the
 * OPL backend's stream to the effects stream.
 *
 * Every stream of the port is an ordinary audio-service client stream
 * (docs/architecture/39-audio.md): a ring this app owns and lends to the
 * service, opened and started by intents on the port's loop (doom_port.h),
 * each sent from the previous one's answer, and rendered on AUDIO_IPC_SPACE by
 * the port's one renderer. */
#ifndef WASMOS_DOOM_SOUND_H
#define WASMOS_DOOM_SOUND_H

#include <stdint.h>

#include "wasmos/audio_client.h"

typedef enum {
    DOOM_STREAM_OFF,      /* not open, closed, or failed */
    DOOM_STREAM_OPENING,  /* OPEN sent */
    DOOM_STREAM_STARTING, /* START sent */
    DOOM_STREAM_RUNNING,
} doom_stream_state_t;

typedef struct doom_stream doom_stream_t;

/* One S16LE stereo stream. The owner sets the callbacks before opening; the
 * helper owns the rest. `on_running` follows START's answer, after the first
 * render. `on_failed` follows any refusal or send failure, after the stream
 * is released; `what` names the step for a log line. */
struct doom_stream {
    doom_stream_state_t state;
    wasmos_audio_stream_t audio;
    void (*on_running)(doom_stream_t* s);
    void (*on_failed)(doom_stream_t* s, const char* what, int32_t code);
};

/* Lend a ring of `capacity` bytes (a power of two) to the audio service at
 * `service`, add the stream to the port's renderer with `fill` and
 * `fill_frames`, and send OPEN; START follows OPEN's answer. Nothing waits.
 * A failure before OPEN is sent is reported through `on_failed`, as a later
 * one is. */
void doom_stream_open(doom_stream_t* s, int32_t service, uint32_t rate, uint32_t capacity,
                      wasmos_audio_fill_fn fill, uint32_t fill_frames);

/* Give the ring back. Releasing it revokes the service's borrow, which ends
 * the stream; what was not yet played is not. */
void doom_stream_close(doom_stream_t* s);

/* OPL music (doom_opl.c), called by the music module in doom_sound.c. */

/* The effects stream runs on the audio service at `service`: open the OPL
 * stream there, if OPL music was initialised. */
void doom_opl_sound_running(int32_t service);

/* The game hands the port's loop a turn (doom_wasmos.c, before each drain):
 * renew the OPL render budget and render. */
void doom_opl_turn(void);

/* There is no effects stream and there will be none: OPL music gives up. */
void doom_opl_no_sound(int32_t code);

#endif
