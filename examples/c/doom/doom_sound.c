/* doom_sound.c - Doom's sound effects and music through the WASMOS audio and
 * midi services.
 *
 * doomgeneric leaves sound to the port: with FEATURE_SOUND, i_sound.c drives a
 * `DG_sound_module` and a `DG_music_module` the port supplies. This file is
 * both. It follows the engine's SDL module (i_sdlsound.c) in what it does with
 * a sound -- the DMX lump format, one sound per channel, the volume and
 * separation law -- and replaces SDL_mixer with a mixer of its own feeding one
 * audio-service stream (docs/architecture/39-audio.md).
 *
 * Stream: S16LE stereo at MIX_RATE, in a ring this app owns and lends to the
 * service (wasmos/audio_client.h). Bring-up never waits: the "audio" service is
 * watched for (svc_watch), then OPEN and START are intents on the app's event
 * loop (doom_port.h), each sent from the previous one's answer. Until the
 * stream runs, sounds are tracked but nothing is mixed.
 *
 * Mixing is card-clocked: the stream is rendered through a renderer
 * (wasmos_audio_renderer_t) on every AUDIO_IPC_SPACE the service sends, which
 * the port's loop handles between frames and while it sleeps, and once more on
 * each engine Update so a new sound starts without waiting for one. Each
 * render tops the ring up to FILL_FRAMES (about three tics) from every active
 * channel, so how far ahead the ring is filled is the latency, and a stream
 * that runs dry plays silence (an underrun the service counts), never a
 * stall.
 *
 * Sounds are mixed nearest-sample, as the original DMX library did, with
 * Doom's volume (0..127) and separation (0 left .. 254 right) per channel; the
 * sum saturates to 16 bits.
 *
 * Music has two backends, chosen by Doom's music device (see "the music
 * device" at the end): the "midi" service, to which the port hands each song
 * as a Standard MIDI File (see "music through the midi service" below), and
 * chocolate-doom's OPL music driver (i_oplmusic.c) playing the WAD's GENMIDI
 * instruments on an emulated OPL3 into a stream of its own (doom_opl.c).
 */

#include <stdint.h>

#include "deh_str.h"
#include "doom_port.h"
#include "doom_sound.h"
#include "doomtype.h"
#include "i_sound.h"
#include "m_argv.h"
#include "m_misc.h"
#include "memio.h"
#include "mus2mid.h"
#include "stdio.h"
#include "string.h"
#include "w_wad.h"
#include "wasmos/audio_client.h"
#include "wasmos/midi_client.h"
#include "z_zone.h"

/* The engine never uses more than snd_channels (8 by default); SDL's module
 * keeps 16, and so does this one. */
#define SOUND_CHANNELS 16
/* Doom's effects are 11025 Hz (a few 22050); mixing at 22050 keeps both exact
 * and leaves the rest of the conversion to the service. */
#define MIX_RATE 22050u
#define FRAME_BYTES 4u
/* Ring data capacity: 16 KiB, about 185 ms at MIX_RATE. */
#define RING_CAPACITY 16384u
/* How far ahead each Update fills the ring: three of Doom's 35 Hz tics. */
#define FILL_FRAMES (MIX_RATE * 3u / 35u)
#define MIX_CHUNK 512u
/* How long to wait for the audio service before giving up on sound. */
#define AUDIO_AWAIT_MS 10000

/* One sound effect, decoded from its DMX lump: unsigned 8-bit mono samples at
 * `rate`. The lump stays cached (PU_STATIC) for the life of the game. */
typedef struct {
    const uint8_t* samples;
    uint32_t length;
    uint32_t rate;
} doom_sfx_t;

typedef struct {
    const doom_sfx_t* sfx; /* NULL when the channel is idle */
    uint64_t pos;          /* Q16 position in the sound's samples */
    uint32_t step;         /* Q16 samples per output frame */
    int32_t left;          /* 0..255 */
    int32_t right;
} doom_channel_t;

/* The effects stream: g_watching while the "audio" service is awaited, then
 * the stream's own states (doom_sound.h). */
static boolean g_watching;
static boolean g_use_sfx_prefix;
static doom_channel_t g_channels[SOUND_CHANNELS];
static wasmos_sys_svc_watch_t g_watch;
static doom_stream_t g_fx;
static wasmos_audio_renderer_t g_renderer;
static boolean g_renderer_registered;
static boolean g_first_effect_logged;
static int32_t g_acc[MIX_CHUNK * 2];
static int16_t g_out[MIX_CHUNK * 2];

/* Doom's engine is only ever told the module works: a sound with no service
 * behind it is silence, as it would be on a machine without a sound card. */
int use_libsamplerate = 0;
float libsamplerate_scale = 0.65f;
char* timidity_cfg_path = "";
char* gus_patch_path = "";
unsigned int gus_ram_kb = 1024;

void I_InitTimidityConfig(void) {}

/* The music module (below) follows the effects stream: it plays only while
 * that stream runs. */
static void music_sound_running(void);
static void music_no_sound(const char* what, int32_t code);

/* ---------------------------------------------------------------- the streams */

static void sound_log(const char* what, int32_t code) {
    printf("[doom] sound: %s (%d)\n", what, (int)code);
}

static int32_t answer_code(const wasmos_ipc_message_t* msg) {
    if (msg->type == AUDIO_IPC_RESP) {
        return 0;
    }
    return msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_AUDIO_BAD_STATE;
}

/* `code` is a packed code where the failing call gave one, -1 where it gives no
 * reason (the intent layer, the loop's handler table); it reaches only a log
 * line. */
static void stream_failed(doom_stream_t* s, const char* what, int32_t code) {
    doom_stream_close(s);
    s->on_failed(s, what, code);
}

static void on_stream_started(void* user, const wasmos_ipc_message_t* msg) {
    doom_stream_t* s = user;
    int32_t code = answer_code(msg);
    if (s->state != DOOM_STREAM_STARTING) {
        return;
    }
    if (code != 0) {
        stream_failed(s, "the audio service refused to start", code);
        return;
    }
    s->state = DOOM_STREAM_RUNNING;
    wasmos_audio_render(&s->audio);
    s->on_running(s);
}

static void on_stream_opened(void* user, const wasmos_ipc_message_t* msg) {
    doom_stream_t* s = user;
    int32_t code = answer_code(msg);
    if (s->state != DOOM_STREAM_OPENING) {
        return;
    }
    if (code != 0) {
        stream_failed(s, "the audio service refused the stream", code);
        return;
    }
    s->audio.id = (int32_t)msg->arg1;
    s->audio.period_bytes = (uint32_t)msg->arg2;
    s->state = DOOM_STREAM_STARTING;
    if (wasmos_sys_intent_send(doom_port_loop(),
                               s->audio.service,
                               doom_port_endpoint(),
                               AUDIO_IPC_START_REQ,
                               s->audio.id,
                               0,
                               0,
                               0,
                               on_stream_started,
                               s,
                               NULL) != 0) {
        stream_failed(s, "start request could not be sent", -1);
    }
}

void doom_stream_open(doom_stream_t* s, int32_t service, uint32_t rate, uint32_t capacity,
                      wasmos_audio_fill_fn fill, uint32_t fill_frames) {
    int32_t rc;
    memset(&s->audio, 0, sizeof(s->audio));
    s->audio.ring_bid = -1;
    s->audio.desc_bid = -1;
    s->state = DOOM_STREAM_OPENING;
    rc = wasmos_audio_prepare(
        &s->audio, service, doom_port_endpoint(), WASMOS_AUDIO_FMT_S16LE, 2, rate, capacity);
    if (rc != 0) {
        stream_failed(s, "cannot set up the stream ring", rc);
        return;
    }
    /* One loop has one AUDIO_IPC_SPACE handler: every stream of the port is
     * rendered by this one renderer. */
    if (!g_renderer_registered) {
        if (wasmos_audio_renderer_register(&g_renderer, doom_port_loop()) != 0) {
            stream_failed(s, "cannot take the space announcements", -1);
            return;
        }
        g_renderer_registered = true;
    }
    wasmos_audio_render_add(&g_renderer, &s->audio, fill, NULL, fill_frames);
    if (wasmos_sys_intent_send(doom_port_loop(),
                               service,
                               doom_port_endpoint(),
                               AUDIO_IPC_OPEN_REQ,
                               s->audio.desc_bid,
                               0,
                               (int32_t)sizeof(wasmos_audio_stream_open_t),
                               0,
                               on_stream_opened,
                               s,
                               NULL) != 0) {
        stream_failed(s, "open request could not be sent", -1);
    }
}

void doom_stream_close(doom_stream_t* s) {
    wasmos_audio_render_remove(&g_renderer, &s->audio);
    wasmos_audio_release(&s->audio);
    s->state = DOOM_STREAM_OFF;
}

static void fx_running(doom_stream_t* s) {
    (void)s;
    printf("[doom] sound stream running\n");
    music_sound_running();
}

static void fx_failed(doom_stream_t* s, const char* what, int32_t code) {
    (void)s;
    sound_log(what, code);
    music_no_sound("no sound stream", code);
}

static void mix_into_ring(void* user, wasmos_audio_stream_t* stream, uint32_t want);

/* "audio" is registered: open the effects stream on it. */
static void on_audio_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    if (!g_watching) {
        return;
    }
    g_watching = false;
    doom_stream_open(&g_fx, endpoint, MIX_RATE, RING_CAPACITY, mix_into_ring, FILL_FRAMES);
}

static void on_audio_missing(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    if (g_watching) {
        g_watching = false;
        sound_log("no audio service; playing without sound", status);
        music_no_sound("no sound stream", status);
    }
}

/* ------------------------------------------------------------------ the mixer */

/* Mix `frames` frames of one channel into g_acc; the channel goes idle at the
 * end of its sound. */
static void mix_channel(doom_channel_t* ch, uint32_t frames) {
    const doom_sfx_t* sfx = ch->sfx;
    for (uint32_t i = 0; i < frames; ++i) {
        uint32_t index = (uint32_t)(ch->pos >> 16);
        if (index >= sfx->length) {
            ch->sfx = NULL;
            return;
        }
        /* Unsigned 8-bit to signed 16-bit; a multiply, since shifting a
         * negative value is undefined in C. */
        int32_t sample = ((int32_t)sfx->samples[index] - 128) * 256;
        g_acc[2 * i] += (sample * ch->left) >> 8;
        g_acc[2 * i + 1] += (sample * ch->right) >> 8;
        ch->pos += ch->step;
    }
}

/* The stream's fill function: `want` frames of every active channel, silence
 * where none plays. */
static void mix_into_ring(void* user, wasmos_audio_stream_t* stream, uint32_t want) {
    (void)user;
    while (want > 0) {
        uint32_t frames = want < MIX_CHUNK ? want : MIX_CHUNK;
        memset(g_acc, 0, frames * 2u * sizeof(g_acc[0]));
        for (int c = 0; c < SOUND_CHANNELS; ++c) {
            if (g_channels[c].sfx != NULL) {
                mix_channel(&g_channels[c], frames);
            }
        }
        for (uint32_t i = 0; i < frames * 2u; ++i) {
            int32_t v = g_acc[i];
            g_out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        (void)wasmos_audio_write(stream, g_out, frames * FRAME_BYTES);
        want -= frames;
    }
}

/* ------------------------------------------------------------- sound effects */

static void sfx_lump_name(sfxinfo_t* sfx, char* buf, size_t buf_len) {
    /* Linked sfx lumps: the lump of the sound linked to. */
    if (sfx->link != NULL) {
        sfx = sfx->link;
    }
    /* Doom adds a DS prefix to sound lumps; Heretic and Hexen do not. */
    if (g_use_sfx_prefix) {
        M_snprintf(buf, buf_len, "ds%s", DEH_String(sfx->name));
    } else {
        M_StringCopy(buf, DEH_String(sfx->name), buf_len);
    }
}

/* Decode a DMX sound lump once, into sfxinfo->driver_data: a format word of 3,
 * a 16-bit rate and a 32-bit sample count, then the samples. As DMX did, a
 * sound of 48 samples or fewer is not played, and the first and last 16
 * samples are skipped (i_sdlsound.c, CacheSFX). */
static const doom_sfx_t* sfx_decode(sfxinfo_t* sfxinfo) {
    if (sfxinfo->driver_data != NULL) {
        return sfxinfo->driver_data;
    }
    int lumpnum = sfxinfo->lumpnum;
    const uint8_t* data = W_CacheLumpNum(lumpnum, PU_STATIC);
    uint32_t lumplen = (uint32_t)W_LumpLength(lumpnum);
    if (lumplen < 8 || data[0] != 0x03 || data[1] != 0x00) {
        return NULL;
    }
    uint32_t rate = (uint32_t)data[2] | ((uint32_t)data[3] << 8);
    uint32_t length = (uint32_t)data[4] | ((uint32_t)data[5] << 8) | ((uint32_t)data[6] << 16) |
                      ((uint32_t)data[7] << 24);
    if (length > lumplen - 8 || length <= 48 || rate == 0) {
        return NULL;
    }
    doom_sfx_t* sfx = Z_Malloc(sizeof(*sfx), PU_STATIC, NULL);
    sfx->samples = data + 8 + 16;
    sfx->length = length - 32;
    sfx->rate = rate;
    sfxinfo->driver_data = sfx;
    return sfx;
}

static boolean snd_init(boolean use_sfx_prefix) {
    g_use_sfx_prefix = use_sfx_prefix;
    memset(g_channels, 0, sizeof(g_channels));
    memset(&g_watch, 0, sizeof(g_watch));
    memset(&g_fx, 0, sizeof(g_fx));
    memset(&g_renderer, 0, sizeof(g_renderer));
    g_renderer_registered = false;
    g_fx.on_running = fx_running;
    g_fx.on_failed = fx_failed;
    g_watching = true;
    int32_t rc = wasmos_sys_svc_watch_start(doom_port_watches(),
                                            &g_watch,
                                            "audio",
                                            AUDIO_AWAIT_MS,
                                            on_audio_bound,
                                            on_audio_missing,
                                            NULL);
    if (rc != 0) {
        g_watching = false;
        sound_log("audio service watch failed", rc);
        music_no_sound("no sound stream", rc);
    }
    /* Accepted either way: without a service, sounds are silence. */
    return true;
}

/* Giving the ring back revokes the service's borrow: the stream ends with the
 * game, and what was not yet played is not. */
static void snd_shutdown(void) {
    if (g_watching) {
        wasmos_sys_svc_watch_stop(&g_watch);
        g_watching = false;
    }
    doom_stream_close(&g_fx);
}

static int snd_get_sfx_lump_num(sfxinfo_t* sfx) {
    char name[9];
    sfx_lump_name(sfx, name, sizeof(name));
    return W_GetNumForName(name);
}

static void snd_update(void) {
    if (g_watching) {
        /* The engine's frames are the only regular call this module gets: the
         * watch's deadline (AUDIO_AWAIT_MS) is checked here, so a system without
         * an audio service gives up and drops the subscription. */
        wasmos_sys_svc_watch_set_expire(doom_port_watches());
    }
    if (g_fx.state == DOOM_STREAM_RUNNING) {
        wasmos_audio_render(&g_fx.audio);
    }
}

/* vol 0..127, sep 0 (left) .. 254 (right), as i_sdlsound.c maps them. */
static void snd_update_params(int channel, int vol, int sep) {
    int32_t left;
    int32_t right;
    if (channel < 0 || channel >= SOUND_CHANNELS) {
        return;
    }
    left = ((254 - sep) * vol) / 127;
    right = (sep * vol) / 127;
    g_channels[channel].left = left < 0 ? 0 : left > 255 ? 255 : left;
    g_channels[channel].right = right < 0 ? 0 : right > 255 ? 255 : right;
}

static int snd_start(sfxinfo_t* sfxinfo, int channel, int vol, int sep) {
    const doom_sfx_t* sfx;
    if (channel < 0 || channel >= SOUND_CHANNELS) {
        return -1;
    }
    sfx = sfx_decode(sfxinfo);
    if (sfx == NULL) {
        return -1;
    }
    if (!g_first_effect_logged) {
        g_first_effect_logged = true;
        printf("[doom] sound: first effect %s\n", sfxinfo->name);
    }
    g_channels[channel].sfx = sfx;
    g_channels[channel].pos = 0;
    g_channels[channel].step = (uint32_t)(((uint64_t)sfx->rate << 16) / MIX_RATE);
    snd_update_params(channel, vol, sep);
    return channel;
}

static void snd_stop(int channel) {
    if (channel >= 0 && channel < SOUND_CHANNELS) {
        g_channels[channel].sfx = NULL;
    }
}

static boolean snd_is_playing(int channel) {
    return channel >= 0 && channel < SOUND_CHANNELS && g_channels[channel].sfx != NULL;
}

/* Sounds are decoded on first use; the lumps are small. */
static void snd_cache(sfxinfo_t* sounds, int num_sounds) {
    (void)sounds;
    (void)num_sounds;
}

static snddevice_t g_sound_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_AWE32,
};

sound_module_t DG_sound_module = {
    g_sound_devices,
    (int)(sizeof(g_sound_devices) / sizeof(g_sound_devices[0])),
    snd_init,
    snd_shutdown,
    snd_get_sfx_lump_num,
    snd_update,
    snd_update_params,
    snd_start,
    snd_stop,
    snd_is_playing,
    snd_cache,
};

/* ------------------------------------------ music through the midi service */

/* Music plays through the "midi" service (docs/architecture/39-audio.md,
 * "Music"): the port converts each song to a Standard MIDI File and the service
 * synthesizes it into a stream of its own.
 *
 * The engine's calls only record what it wants -- which song, playing or not,
 * looping, paused, at what volume. mus_advance() compares that with what the
 * service holds and sends the one request that brings them closer, as an
 * intent on the port's loop; the request's answer calls it again. So at most
 * one music request is in flight, nothing waits for an answer, and a burst of
 * engine calls (stop, unregister, register, play on every level change)
 * collapses into the requests its end state needs.
 *
 * Without a running effects stream (no audio service or no sound card), a midi
 * service or a SoundFont, the first refusal is logged and music stays off; the
 * game runs on in silence. */

/* How long to wait for the midi service before giving up on music. */
#define MIDI_AWAIT_MS 10000
/* MIDI_IPC_VOLUME_REQ's unity gain (Q16). */
#define MIDI_UNITY_VOLUME 65536u

/* One registered song: a Standard MIDI File, followed in the same zone block by
 * its bytes. `serial` numbers songs in the order the engine registers them,
 * from 1 (the title screen's), and tells apart songs that reuse a freed song's
 * address. */
typedef struct {
    uint32_t serial;
    uint32_t len;
    boolean refused; /* the service refused it; it is not offered again */
    uint8_t midi[];
} doom_song_t;

typedef enum {
    MUS_OFF,   /* not initialised, no midi service, or music refused for good */
    MUS_WATCH, /* waiting for "midi" */
    MUS_READY, /* the service is known; requests flow */
} doom_music_state_t;

static doom_music_state_t g_mus_state = MUS_OFF;
static wasmos_sys_svc_watch_t g_mus_watch;
static int32_t g_midi = -1;
static uint32_t g_mus_next_serial = 1;
static boolean g_mus_busy;          /* a request is in flight */
static int32_t g_mus_sent;          /* its opcode */
static boolean g_mus_give_up;       /* close what is open, then stop */
static int32_t g_mus_file_bid = -1; /* OPEN's lent file buffer, held until the answer */

/* What the engine asked for. A PlaySong bumps want_play_seq, so playing the
 * same song again restarts it. */
static doom_song_t* g_want_song;
static boolean g_want_play;
static boolean g_want_loop;
static boolean g_want_paused;
static uint32_t g_want_play_seq;
static uint32_t g_want_volume = MIDI_UNITY_VOLUME;

/* What the service holds: the open song (serial 0 when none) and its state. */
static uint32_t g_have_serial;
static int32_t g_have_id = -1;
static uint32_t g_have_len;
static boolean g_have_play;
static boolean g_have_loop;
static boolean g_have_paused;
static uint32_t g_have_play_seq;
static uint32_t g_have_volume = MIDI_UNITY_VOLUME;

static void mus_advance(void);

static void mus_release_file(void) {
    if (g_mus_file_bid > 0) {
        (void)wasmos_xfer_buffer_release(g_mus_file_bid);
    }
    g_mus_file_bid = -1;
}

static void mus_forget_song(void) {
    g_have_serial = 0;
    g_have_id = -1;
    g_have_play = false;
    g_have_loop = false;
    g_have_paused = false;
    g_have_volume = MIDI_UNITY_VOLUME;
}

/* Music is off for the rest of the game: what is open in the service is closed
 * first, then no request is sent again. */
static void mus_give_up(const char* what, int32_t code) {
    if (!g_mus_give_up) {
        printf("[doom] music: %s (%d); playing without music\n", what, (int)code);
    }
    g_mus_give_up = true;
}

static int32_t mus_answer_code(const wasmos_ipc_message_t* msg) {
    if (msg->type == MIDI_IPC_RESP) {
        return 0;
    }
    if (msg->type == MIDI_IPC_ERROR && msg->arg0 < 0) {
        return (int32_t)msg->arg0;
    }
    return WASMOS_ERR_MIDI_BAD_STATE;
}

static void mus_on_answer(void* user, const wasmos_ipc_message_t* msg) {
    int32_t code = mus_answer_code(msg);
    int32_t sent = g_mus_sent;
    (void)user;
    g_mus_busy = false;
    if (sent == MIDI_IPC_OPEN_REQ) {
        /* The service copied the file before answering. */
        mus_release_file();
    }
    if (sent == MIDI_IPC_CLOSE_REQ) {
        /* Closed, or already gone (NO_SONG): either way nothing is open. */
        mus_forget_song();
    } else if (code == WASMOS_ERR_MIDI_NO_SOUNDFONT) {
        mus_give_up("the midi service has no SoundFont", code);
    } else if (code == WASMOS_ERR_MIDI_NO_AUDIO) {
        mus_give_up("the midi service has no audio stream", code);
    } else if (code == WASMOS_ERR_MIDI_BAD_STATE &&
               (sent == MIDI_IPC_PAUSE_REQ || sent == MIDI_IPC_RESUME_REQ)) {
        /* The song ended (MIDI_IPC_END is on its way) or stopped while the
         * request travelled: it is not playing, which is no fault of the song. */
        g_have_play = false;
        g_have_paused = false;
    } else if (code != 0) {
        /* A refusal of this song: it is closed and not offered again. */
        printf("[doom] music: request 0x%x refused (%d)\n", (unsigned)sent, (int)code);
        if (g_want_song != NULL && g_want_song->serial == g_have_serial) {
            g_want_song->refused = true;
        }
        if (sent == MIDI_IPC_OPEN_REQ) {
            mus_forget_song();
        }
    } else if (sent == MIDI_IPC_OPEN_REQ) {
        g_have_id = (int32_t)msg->arg1;
    } else if (sent == MIDI_IPC_PLAY_REQ) {
        g_have_play = true;
        g_have_paused = false;
        printf("[doom] music: playing song %u (%u bytes)\n",
               (unsigned)g_have_serial,
               (unsigned)g_have_len);
    } else if (sent == MIDI_IPC_STOP_REQ) {
        g_have_play = false;
        g_have_paused = false;
    } else if (sent == MIDI_IPC_PAUSE_REQ) {
        g_have_paused = true;
    } else if (sent == MIDI_IPC_RESUME_REQ) {
        g_have_paused = false;
    }
    mus_advance();
}

/* MIDI_IPC_END: the song played out, the service closed its stream and rewound
 * it. A song the engine asked to play once is then no longer playing. */
static void mus_on_end(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->source != g_midi || g_have_serial == 0 || (int32_t)msg->arg0 != g_have_id) {
        return;
    }
    g_have_play = false;
    g_have_paused = false;
    if (g_want_song != NULL && g_want_song->serial == g_have_serial &&
        g_want_play_seq == g_have_play_seq) {
        g_want_play = false;
    }
    mus_advance();
}

/* Send one request as an intent; false when it could not be sent. The intent
 * layer does not say why, and the usual reason, a full queue at the service
 * (IPC_ERR_FULL, docs/architecture/09-process-and-ipc.md), is transient: the
 * caller leaves its state as it was, and the next mus_advance() -- at the
 * latest from the next engine frame's mus_poll() -- derives the same request
 * again. Every failed send is retried that way, a dead service's too.
 * TODO: a midi service that ends (or is restarted) with a request in flight
 * never answers it; g_mus_busy then stays set and music stays silent for the
 * rest of the game. Following the service's hangup would end that.
 * TODO(#502): the audio service announces space every period, so a midi service
 * that renders slower than real time keeps its queue full and these retries
 * keep failing; the song in play then never changes. */
static boolean mus_send(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2) {
    if (wasmos_sys_intent_send(doom_port_loop(),
                               g_midi,
                               doom_port_endpoint(),
                               type,
                               arg0,
                               arg1,
                               arg2,
                               0,
                               mus_on_answer,
                               NULL,
                               NULL) != 0) {
        return false;
    }
    g_mus_sent = type;
    g_mus_busy = true;
    return true;
}

/* Lend the service a buffer holding a song and OPEN it. The buffer is this
 * client's; it is released when the answer comes, whatever it says. */
static void mus_open(const doom_song_t* song) {
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)song->len);
    if (bid < 0) {
        mus_give_up("no transfer buffer for a song", bid);
        return;
    }
    g_mus_file_bid = bid;
    int32_t rc = wasmos_xfer_buffer_write(bid, song->midi, (int32_t)song->len, 0);
    if (rc == 0) {
        rc = wasmos_xfer_buffer_borrow(g_midi, bid, WASMOS_BUFFER_GRANT_READ);
    }
    if (rc < 0) {
        mus_release_file();
        mus_give_up("cannot lend a song to the midi service", rc);
        return;
    }
    if (!mus_send(MIDI_IPC_OPEN_REQ, bid, 0, (int32_t)song->len)) {
        mus_release_file();
        return;
    }
    g_have_serial = song->serial;
    g_have_len = song->len;
    g_have_id = -1;
}

/* Send the next request that brings the service's state to the engine's. */
static void mus_advance(void) {
    if (g_mus_state != MUS_READY || g_mus_busy) {
        return;
    }
    doom_song_t* want = g_want_song;
    if (g_mus_give_up || (want != NULL && want->refused)) {
        want = NULL;
    }
    if (g_have_serial != 0 && (want == NULL || want->serial != g_have_serial)) {
        if (g_have_id < 0) {
            mus_forget_song();
        } else {
            (void)mus_send(MIDI_IPC_CLOSE_REQ, g_have_id, 0, 0);
            return;
        }
    }
    if (g_mus_give_up) {
        g_mus_state = MUS_OFF;
        return;
    }
    if (want == NULL) {
        return;
    }
    if (g_have_serial == 0) {
        /* A song is opened only to be played, and only once the effects stream
         * runs: the service loads its SoundFont (about 100 MiB) on the first
         * OPEN, and a machine without a sound card would pay that for a song
         * it can never hear. */
        if (g_want_play && g_fx.state == DOOM_STREAM_RUNNING) {
            mus_open(want);
        }
        return;
    }
    /* LOOP, VOLUME and PLAY record what they asked for when sent: a refusal
     * marks the song refused, so the record never has to be taken back. */
    if (g_have_loop != g_want_loop) {
        if (mus_send(MIDI_IPC_LOOP_REQ, g_have_id, g_want_loop ? 1 : 0, 0)) {
            g_have_loop = g_want_loop;
        }
        return;
    }
    if (g_have_volume != g_want_volume) {
        if (mus_send(MIDI_IPC_VOLUME_REQ, g_have_id, (int32_t)g_want_volume, 0)) {
            g_have_volume = g_want_volume;
        }
        return;
    }
    if (g_have_play && (!g_want_play || g_have_play_seq != g_want_play_seq)) {
        (void)mus_send(MIDI_IPC_STOP_REQ, g_have_id, 0, 0);
        return;
    }
    if (g_want_play && !g_have_play) {
        if (mus_send(MIDI_IPC_PLAY_REQ, g_have_id, 0, 0)) {
            g_have_play_seq = g_want_play_seq;
        }
        return;
    }
    if (g_have_play && g_have_paused != g_want_paused) {
        (void)mus_send(g_want_paused ? MIDI_IPC_PAUSE_REQ : MIDI_IPC_RESUME_REQ, g_have_id, 0, 0);
    }
}

/* "midi" is registered: requests can flow. */
static void on_midi_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    if (g_mus_state != MUS_WATCH) {
        return;
    }
    g_midi = endpoint;
    g_mus_state = MUS_READY;
    mus_advance();
}

static void on_midi_missing(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    if (g_mus_state == MUS_WATCH) {
        g_mus_state = MUS_OFF;
        printf("[doom] music: no midi service (%d); playing without music\n", (int)status);
    }
}

static boolean mus_init(void) {
    memset(&g_mus_watch, 0, sizeof(g_mus_watch));
    g_mus_state = MUS_WATCH;
    if (wasmos_sys_event_register(doom_port_loop(), MIDI_IPC_END, mus_on_end, NULL) != 0 ||
        wasmos_sys_svc_watch_start(doom_port_watches(),
                                   &g_mus_watch,
                                   WASMOS_MIDI_CLASS,
                                   MIDI_AWAIT_MS,
                                   on_midi_bound,
                                   on_midi_missing,
                                   NULL) != 0) {
        g_mus_state = MUS_OFF;
        printf("[doom] music: cannot watch for the midi service; playing without music\n");
    }
    /* Accepted either way: without the service, music is silence. */
    return true;
}

/* The process is about to end: the open song is closed (the service would also
 * close it when this endpoint goes away), and the file buffer is released. */
static void mus_shutdown(void) {
    if (g_mus_state == MUS_WATCH) {
        wasmos_sys_svc_watch_stop(&g_mus_watch);
    }
    if (g_mus_state == MUS_READY && g_have_id >= 0) {
        (void)wasmos_ipc_send(
            g_midi, doom_port_endpoint(), MIDI_IPC_CLOSE_REQ, 0, g_have_id, 0, 0, 0);
    }
    mus_release_file();
    mus_forget_song();
    g_mus_state = MUS_OFF;
}

/* The engine's frames are the only regular call this module gets: the watch's
 * deadline (MIDI_AWAIT_MS) is checked here, as snd_update does for "audio",
 * and a request that could not be sent is sent again. */
static void mus_poll(void) {
    if (g_mus_state == MUS_WATCH) {
        wasmos_sys_svc_watch_set_expire(doom_port_watches());
    }
    mus_advance();
}

/* volume 0..127. */
static void mus_set_volume(int volume) {
    if (volume < 0) {
        volume = 0;
    } else if (volume > 127) {
        volume = 127;
    }
    g_want_volume = (uint32_t)(((uint64_t)MIDI_UNITY_VOLUME * (uint32_t)volume) / 127u);
    mus_advance();
}

static void mus_pause(void) {
    g_want_paused = true;
    mus_advance();
}

static void mus_resume(void) {
    g_want_paused = false;
    mus_advance();
}

/* A Doom song is a MUS lump; mus2mid (from the engine) converts it to a
 * Standard MIDI File. A lump that already is one is kept as it is. The engine
 * releases its lump after unregistering, so the song keeps its own copy. */
static void* mus_register(void* data, int len) {
    static const uint8_t mus_magic[4] = {'M', 'U', 'S', 0x1a};
    static const uint8_t midi_magic[4] = {'M', 'T', 'h', 'd'};
    const uint8_t* midi = data;
    size_t midi_len = len > 0 ? (size_t)len : 0;
    MEMFILE* out = NULL;
    doom_song_t* song;

    if (data == NULL || midi_len < 4) {
        return NULL;
    }
    if (memcmp(data, mus_magic, 4) == 0) {
        MEMFILE* in = mem_fopen_read(data, midi_len);
        void* buf = NULL;
        out = mem_fopen_write();
        /* mus2mid returns true on failure. */
        if (mus2mid(in, out)) {
            mem_fclose(in);
            mem_fclose(out);
            printf("[doom] music: a MUS lump could not be converted\n");
            return NULL;
        }
        mem_fclose(in);
        mem_get_buf(out, &buf, &midi_len);
        midi = buf;
    } else if (memcmp(data, midi_magic, 4) != 0) {
        printf("[doom] music: a song lump is neither MUS nor MIDI\n");
        return NULL;
    }
    song = Z_Malloc((int)(sizeof(*song) + midi_len), PU_STATIC, NULL);
    song->serial = g_mus_next_serial++;
    song->len = (uint32_t)midi_len;
    song->refused = false;
    memcpy(song->midi, midi, midi_len);
    if (out != NULL) {
        mem_fclose(out);
    }
    return song;
}

static void mus_unregister(void* handle) {
    doom_song_t* song = handle;
    if (song == NULL) {
        return;
    }
    if (g_want_song == song) {
        g_want_song = NULL;
        g_want_play = false;
    }
    Z_Free(song);
    mus_advance();
}

static void mus_play(void* handle, boolean looping) {
    g_want_song = handle;
    g_want_play = handle != NULL;
    g_want_loop = looping;
    g_want_paused = false;
    g_want_play_seq++;
    mus_advance();
}

static void mus_stop(void) {
    g_want_play = false;
    mus_advance();
}

static boolean mus_is_playing(void) {
    return g_want_song != NULL && g_want_play;
}

static snddevice_t g_music_devices[] = {
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_GENMIDI,
    SNDDEVICE_AWE32,
};

static music_module_t g_midi_music = {
    g_music_devices,
    (int)(sizeof(g_music_devices) / sizeof(g_music_devices[0])),
    mus_init,
    mus_shutdown,
    mus_set_volume,
    mus_pause,
    mus_resume,
    mus_register,
    mus_unregister,
    mus_play,
    mus_stop,
    mus_is_playing,
    mus_poll,
};

/* ------------------------------------------------------------ the music device */

/* Doom's music device picks the backend, as chocolate-doom's i_sound.c does with
 * its modules' device lists: SB and AdLib play through the OPL emulation, the
 * General MIDI devices through the midi service, and any other device (none,
 * PC speaker, CD) plays no music. doomgeneric compiles the engine's config load
 * out, so the device is snd_musicdevice's default, the SB, unless the port's
 * argument "-music opl" or "-music midi" names one for the run.
 *
 * OPL emulation renders in real time only under WARP: Nuked-OPL3 costs about
 * 70 ms of CPU per second of music on WARP (Apple M-series, HVF) and over four
 * seconds on wasm3. A wasm3 kernel therefore plays an OPL device through the
 * midi service, and says so. The OPL driver needs the WAD's GENMIDI lump;
 * every IWAD has one, and a WAD without it ends the game in W_CacheLumpName
 * (I_Error) when the driver starts.
 *
 * The engine ignores Init's answer and calls this module whatever happened, so
 * every call checks that a backend was chosen. Both backends follow the effects
 * stream: music plays only while it runs. */

static const music_module_t* g_music;
static boolean g_sound_lost;
static int32_t g_sound_lost_code;
static const char* g_sound_lost_what;

static boolean device_in(const music_module_t* m, int device) {
    for (int i = 0; i < m->num_sound_devices; ++i) {
        if ((int)m->sound_devices[i] == device) {
            return true;
        }
    }
    return false;
}

static void music_sound_running(void) {
    if (g_music == &g_midi_music) {
        mus_advance();
    } else if (g_music == &music_opl_module) {
        doom_opl_sound_running(g_fx.audio.service);
    }
}

static void music_no_sound(const char* what, int32_t code) {
    g_sound_lost = true;
    g_sound_lost_what = what;
    g_sound_lost_code = code;
    if (g_music == &g_midi_music) {
        mus_give_up(what, code);
    } else if (g_music == &music_opl_module) {
        doom_opl_no_sound(code);
    }
}

/* snd_musicdevice, or the device "-music" names. */
static int music_device(void) {
    int p = M_CheckParmWithArgs("-music", 1);
    if (p > 0) {
        const char* name = myargv[p + 1];
        if (strcasecmp(name, "opl") == 0) {
            return SNDDEVICE_SB;
        }
        if (strcasecmp(name, "midi") == 0) {
            return SNDDEVICE_GENMIDI;
        }
        printf("[doom] music: -music takes opl or midi, not %s\n", name);
    }
    return snd_musicdevice;
}

static boolean music_init(void) {
    int device = music_device();
    g_music = NULL;
    if (device_in(&music_opl_module, device)) {
        if (wasmos_kernel_runtime() == 0) {
            printf("[doom] music: OPL needs WARP (wasm3 renders it slower than real time); "
                   "playing through the midi service\n");
        } else if (music_opl_module.Init()) {
            g_music = &music_opl_module;
            printf("[doom] music: playing through the OPL emulation\n");
        } else {
            printf("[doom] music: the OPL driver did not start; "
                   "playing through the midi service\n");
        }
        if (g_music == NULL) {
            device = SNDDEVICE_GENMIDI;
        }
    }
    if (g_music == NULL && device_in(&g_midi_music, device)) {
        g_music = &g_midi_music;
        printf("[doom] music: playing through the midi service\n");
        (void)g_midi_music.Init();
    }
    if (g_music == NULL) {
        printf("[doom] music: device %d plays no music\n", device);
        return false;
    }
    if (g_sound_lost) {
        music_no_sound(g_sound_lost_what, g_sound_lost_code);
    } else if (g_fx.state == DOOM_STREAM_RUNNING) {
        music_sound_running();
    }
    return true;
}

static void music_shutdown(void) {
    if (g_music != NULL) {
        g_music->Shutdown();
    }
}

static void music_set_volume(int volume) {
    if (g_music != NULL) {
        g_music->SetMusicVolume(volume);
    }
}

static void music_pause(void) {
    if (g_music != NULL) {
        g_music->PauseMusic();
    }
}

static void music_resume(void) {
    if (g_music != NULL) {
        g_music->ResumeMusic();
    }
}

static void* music_register(void* data, int len) {
    return g_music != NULL ? g_music->RegisterSong(data, len) : NULL;
}

static void music_unregister(void* handle) {
    if (g_music != NULL) {
        g_music->UnRegisterSong(handle);
    }
}

static void music_play(void* handle, boolean looping) {
    if (g_music != NULL) {
        g_music->PlaySong(handle, looping);
    }
}

static void music_stop(void) {
    if (g_music != NULL) {
        g_music->StopSong();
    }
}

static boolean music_is_playing(void) {
    return g_music != NULL && g_music->MusicIsPlaying();
}

/* The engine's frames are the only regular call; the midi backend retries what
 * it could not send. The OPL backend has no poll: it renders on space within a
 * budget the port's loop renews (doom_opl_turn). */
static void music_poll(void) {
    if (g_music != NULL && g_music->Poll != NULL) {
        g_music->Poll();
    }
}

static snddevice_t g_all_music_devices[] = {
    SNDDEVICE_ADLIB,
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_GENMIDI,
    SNDDEVICE_AWE32,
};

music_module_t DG_music_module = {
    g_all_music_devices,
    (int)(sizeof(g_all_music_devices) / sizeof(g_all_music_devices[0])),
    music_init,
    music_shutdown,
    music_set_volume,
    music_pause,
    music_resume,
    music_register,
    music_unregister,
    music_play,
    music_stop,
    music_is_playing,
    music_poll,
};
