/* doom_sound.c - Doom's sound effects through the WASMOS audio service.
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
 * Music (MUS for an OPL synthesizer) is not played: the music module accepts
 * every call and plays nothing.
 */

#include <stdint.h>

#include "deh_str.h"
#include "doom_port.h"
#include "doomtype.h"
#include "i_sound.h"
#include "m_misc.h"
#include "stdio.h"
#include "string.h"
#include "w_wad.h"
#include "wasmos/audio_client.h"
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

typedef enum {
    SND_OFF,      /* not initialised, or no audio service */
    SND_WATCH,    /* waiting for "audio" */
    SND_OPENING,  /* OPEN sent */
    SND_STARTING, /* START sent */
    SND_RUNNING,
} doom_sound_state_t;

static doom_sound_state_t g_state = SND_OFF;
static boolean g_use_sfx_prefix;
static doom_channel_t g_channels[SOUND_CHANNELS];
static wasmos_sys_svc_watch_t g_watch;
static wasmos_audio_stream_t g_stream;
static wasmos_audio_renderer_t g_renderer;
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

/* ----------------------------------------------------------------- the stream */

static void sound_log(const char* what, int32_t code) {
    printf("[doom] sound: %s (%d)\n", what, (int)code);
}

static void stream_failed(const char* what, int32_t code) {
    sound_log(what, code);
    wasmos_audio_render_remove(&g_renderer, &g_stream);
    wasmos_audio_release(&g_stream);
    g_state = SND_OFF;
}

static int32_t answer_code(const wasmos_ipc_message_t* msg) {
    if (msg->type == AUDIO_IPC_RESP) {
        return 0;
    }
    return msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_AUDIO_BAD_STATE;
}

static void on_started(void* user, const wasmos_ipc_message_t* msg) {
    int32_t code = answer_code(msg);
    (void)user;
    if (g_state != SND_STARTING) {
        return;
    }
    if (code != 0) {
        stream_failed("the audio service refused to start", code);
        return;
    }
    g_state = SND_RUNNING;
    printf("[doom] sound stream running\n");
    wasmos_audio_render(&g_stream);
}

static void on_opened(void* user, const wasmos_ipc_message_t* msg) {
    int32_t code = answer_code(msg);
    (void)user;
    if (g_state != SND_OPENING) {
        return;
    }
    if (code != 0) {
        stream_failed("the audio service refused the stream", code);
        return;
    }
    g_stream.id = (int32_t)msg->arg1;
    g_stream.period_bytes = (uint32_t)msg->arg2;
    g_state = SND_STARTING;
    if (wasmos_sys_intent_send(doom_port_loop(),
                               g_stream.service,
                               doom_port_endpoint(),
                               AUDIO_IPC_START_REQ,
                               g_stream.id,
                               0,
                               0,
                               0,
                               on_started,
                               NULL,
                               NULL) != 0) {
        stream_failed("start request could not be sent", -1);
    }
}

static void mix_into_ring(void* user, wasmos_audio_stream_t* stream, uint32_t want);

/* "audio" is registered: lend it a ring and open the stream. */
static void on_audio_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    int32_t rc;
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    if (g_state != SND_WATCH) {
        return;
    }
    rc = wasmos_audio_prepare(&g_stream,
                              endpoint,
                              doom_port_endpoint(),
                              WASMOS_AUDIO_FMT_S16LE,
                              2,
                              MIX_RATE,
                              RING_CAPACITY);
    if (rc != 0) {
        stream_failed("cannot set up the stream ring", rc);
        return;
    }
    if (wasmos_audio_renderer_register(&g_renderer, doom_port_loop()) != 0) {
        stream_failed("cannot take the space announcements", -1);
        return;
    }
    wasmos_audio_render_add(&g_renderer, &g_stream, mix_into_ring, NULL, FILL_FRAMES);
    g_state = SND_OPENING;
    if (wasmos_sys_intent_send(doom_port_loop(),
                               endpoint,
                               doom_port_endpoint(),
                               AUDIO_IPC_OPEN_REQ,
                               g_stream.desc_bid,
                               0,
                               (int32_t)sizeof(wasmos_audio_stream_open_t),
                               0,
                               on_opened,
                               NULL,
                               NULL) != 0) {
        stream_failed("open request could not be sent", -1);
    }
}

static void on_audio_missing(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    if (g_state == SND_WATCH) {
        g_state = SND_OFF;
        sound_log("no audio service; playing without sound", status);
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
    memset(&g_stream, 0, sizeof(g_stream));
    memset(&g_renderer, 0, sizeof(g_renderer));
    g_stream.ring_bid = -1;
    g_stream.desc_bid = -1;
    g_state = SND_WATCH;
    if (wasmos_sys_svc_watch_start(doom_port_watches(),
                                   &g_watch,
                                   "audio",
                                   AUDIO_AWAIT_MS,
                                   on_audio_bound,
                                   on_audio_missing,
                                   NULL) != 0) {
        g_state = SND_OFF;
        sound_log("audio service watch failed", -1);
    }
    /* Accepted either way: without a service, sounds are silence. */
    return true;
}

/* Giving the ring back revokes the service's borrow: the stream ends with the
 * game, and what was not yet played is not. */
static void snd_shutdown(void) {
    if (g_state == SND_WATCH) {
        wasmos_sys_svc_watch_stop(&g_watch);
    }
    wasmos_audio_render_remove(&g_renderer, &g_stream);
    wasmos_audio_release(&g_stream);
    g_state = SND_OFF;
}

static int snd_get_sfx_lump_num(sfxinfo_t* sfx) {
    char name[9];
    sfx_lump_name(sfx, name, sizeof(name));
    return W_GetNumForName(name);
}

static void snd_update(void) {
    if (g_state == SND_WATCH) {
        /* The engine's frames are the only regular call this module gets: the
         * watch's deadline (AUDIO_AWAIT_MS) is checked here, so a system without
         * an audio service gives up and drops the subscription. */
        wasmos_sys_svc_watch_set_expire(doom_port_watches());
    }
    if (g_state == SND_RUNNING) {
        wasmos_audio_render(&g_stream);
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

/* ------------------------------------------------------------------ music */

static boolean mus_init(void) {
    return true;
}

static void mus_noop(void) {}

static void mus_set_volume(int volume) {
    (void)volume;
}

static void* mus_register(void* data, int len) {
    (void)data;
    (void)len;
    return NULL;
}

static void mus_unregister(void* handle) {
    (void)handle;
}

static void mus_play(void* handle, boolean looping) {
    (void)handle;
    (void)looping;
}

static boolean mus_is_playing(void) {
    return false;
}

static snddevice_t g_music_devices[] = {
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_GENMIDI,
    SNDDEVICE_AWE32,
};

music_module_t DG_music_module = {
    g_music_devices,
    (int)(sizeof(g_music_devices) / sizeof(g_music_devices[0])),
    mus_init,
    mus_noop,
    mus_set_volume,
    mus_noop,
    mus_noop,
    mus_register,
    mus_unregister,
    mus_play,
    mus_noop,
    mus_is_playing,
    NULL,
};
