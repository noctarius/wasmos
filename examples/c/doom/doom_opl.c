/* doom_opl.c - the OPL library chocolate-doom's OPL music driver drives
 * (libs/chocolate-doom/opl/opl.h), for Doom on WASMOS: a software OPL3
 * (Nuked-OPL3, libs/nuked-opl3) rendered into an audio stream of its own.
 *
 * chocolate-doom's i_oplmusic.c plays Doom's songs the way DMX did on an
 * AdLib or Sound Blaster: it loads the GENMIDI instrument lump and turns MIDI
 * events into OPL register writes, timed by callbacks it schedules on the OPL
 * library's clock. On a PC that library talks to the card's ports; in
 * chocolate-doom's SDL build (opl_sdl.c) it feeds an emulator from the audio
 * thread. This file takes that place for one thread and one event loop:
 *
 * - The clock is frames rendered. The OPL stream is rendered on
 *   AUDIO_IPC_SPACE (doom_sound.h); each render generates samples up to the
 *   next scheduled callback, advances the clock by the frames generated, and
 *   runs every callback that is due. The music therefore keeps time with the
 *   card, never with the game's frame rate, and stands still until the stream
 *   runs.
 * - Callbacks run on the port's loop, between engine frames, as the engine's
 *   own calls do: OPL_Lock and OPL_Unlock have nothing to exclude.
 * - Rendering is bounded per turn of the port's loop (OPL_TURN_BUDGET). The
 *   loop drains its queue each time the game hands it a turn -- every engine
 *   tick and every sleep, including the sleeps inside a screen wipe, which
 *   runs for about a second within one tick -- and every space announcement
 *   asks for the frames the card played since the last one. Where the
 *   emulator is slower than real time (WARP under TCG emulation, at about
 *   1.1 s of CPU per second of music) those announcements would arrive faster
 *   than their renders finish and the drain would never return to the game.
 *   Bounded, an announcement past the budget renders nothing, the drain ends,
 *   and the next turn (doom_opl_turn) renews the budget and renders again;
 *   meanwhile the ring may run dry and the card plays silence (an underrun).
 * - Each song reaches chocolate-doom's MIDI reader through a file:
 *   I_OPL_RegisterSong writes it to /tmp/doom.mid (M_TempFile), loads it and
 *   removes it, with stdio on the game loop. That is a few fs-manager round
 *   trips per song change, and fs-manager depends on nothing of Doom's.
 *   TODO: the name is fixed, so two Doom processes changing songs at the same
 *   moment can load each other's song; i_oplmusic.c takes no other name.
 * - Register writes go straight to the emulator (buffered, as opl_sdl.c writes
 *   them, so a burst of writes is spread over the next samples). The chip's
 *   timers exist only for the detection sequence a real card needs; the
 *   emulator is always present, so OPL_Init reports an OPL3 without probing,
 *   and timer registers are not modelled.
 * - The stream is S16LE stereo at OPL_RATE, the audio service's canonical rate,
 *   so the service never resamples it. Nuked-OPL3 runs at the chip's native
 *   49 716 Hz and resamples to OPL_RATE itself. It opens on the audio service
 *   once the effects stream runs there; without one, music is silent.
 *
 * i_oplmusic.c and midifile.c are compiled against chocolate-doom's own
 * headers and link with doomgeneric's engine. The engine lacks a few helpers
 * they call, which are defined at the end of this file. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "doom_sound.h"
#include "opl.h"
#include "opl3.h"
#include "opl_queue.h"

/* The stream rate: the audio service's canonical rate. */
#define OPL_RATE 48000u
#define OPL_FRAME_BYTES 4u
/* Ring data capacity: 32 KiB, about 170 ms at OPL_RATE. */
#define OPL_RING_CAPACITY 32768u
/* How far ahead the ring is filled: 100 ms. */
#define OPL_FILL_FRAMES (OPL_RATE / 10u)
/* The most rendered in one turn of the port's loop: 200 ms, twice the fill.
 * The game hands the loop a turn at least once per tick, so even a game
 * running at 5 ticks per second keeps the ring full. */
#define OPL_TURN_BUDGET (OPL_RATE / 5u)
#define OPL_CHUNK 512u

typedef enum {
    OPL_OFF,     /* not initialised, or given up */
    OPL_WAITING, /* initialised; the effects stream does not run yet */
    OPL_STREAM,  /* the OPL stream is opening or running */
} doom_opl_state_t;

static doom_opl_state_t g_opl_state = OPL_OFF;
static opl3_chip g_chip;
static opl_callback_queue_t* g_queue;
static doom_stream_t g_opl_stream;
static int16_t g_opl_out[OPL_CHUNK * 2];
/* Frames this turn of the loop may still render (see doom_opl_turn). */
static uint32_t g_budget;

/* The clock: frames generated since OPL_Init, and the time they make. Time is
 * derived from the frame count, so it never drifts by rounding. */
static uint64_t g_frames;
static uint64_t g_now_us;
/* While paused the clock runs on but callbacks do not come due: their times
 * are shifted by the time spent paused (opl_sdl.c's pause_offset). */
static int g_paused;
static uint64_t g_pause_offset;

static void opl_give_up(const char* what, int32_t code) {
    if (g_opl_state != OPL_OFF) {
        printf("[doom] music: %s (%d); playing without music\n", what, (int)code);
    }
    g_opl_state = OPL_OFF;
}

/* Advance the clock by `frames` and run every callback that has come due. A
 * callback may schedule further callbacks, including ones already due. */
static void opl_advance(uint32_t frames) {
    uint64_t before = g_now_us;
    g_frames += frames;
    g_now_us = (g_frames * OPL_SECOND) / OPL_RATE;
    if (g_paused) {
        g_pause_offset += g_now_us - before;
    }
    while (!OPL_Queue_IsEmpty(g_queue) && g_now_us >= OPL_Queue_Peek(g_queue) + g_pause_offset) {
        opl_callback_t callback;
        void* data;
        if (!OPL_Queue_Pop(g_queue, &callback, &data)) {
            break;
        }
        callback(data);
    }
}

/* Frames to generate before the next callback is due, at most `limit`. */
static uint32_t opl_frames_to_next(uint32_t limit) {
    if (g_paused || OPL_Queue_IsEmpty(g_queue)) {
        return limit;
    }
    uint64_t due = OPL_Queue_Peek(g_queue) + g_pause_offset;
    if (due <= g_now_us) {
        return 0;
    }
    /* Rounded up, so the callback is due once these frames are generated. */
    uint64_t frames = ((due - g_now_us) * OPL_RATE + OPL_SECOND - 1) / OPL_SECOND;
    return frames < limit ? (uint32_t)frames : limit;
}

/* The OPL stream's fill function: `want` frames of the chip's output, with
 * every callback run at the frame its time names. */
static void opl_fill(void* user, wasmos_audio_stream_t* stream, uint32_t want) {
    (void)user;
    if (want > g_budget) {
        want = g_budget;
    }
    g_budget -= want;
    while (want > 0) {
        uint32_t frames = opl_frames_to_next(want < OPL_CHUNK ? want : OPL_CHUNK);
        if (frames > 0) {
            OPL3_GenerateStream(&g_chip, g_opl_out, frames);
            (void)wasmos_audio_write(stream, g_opl_out, frames * OPL_FRAME_BYTES);
            want -= frames;
        }
        opl_advance(frames);
    }
}

static void opl_stream_running(doom_stream_t* s) {
    (void)s;
    printf("[doom] music: OPL stream running\n");
}

static void opl_stream_failed(doom_stream_t* s, const char* what, int32_t code) {
    (void)s;
    opl_give_up(what, code);
}

void doom_opl_sound_running(int32_t service) {
    if (g_opl_state != OPL_WAITING) {
        return;
    }
    g_opl_state = OPL_STREAM;
    doom_stream_open(
        &g_opl_stream, service, OPL_RATE, OPL_RING_CAPACITY, opl_fill, OPL_FILL_FRAMES);
}

void doom_opl_turn(void) {
    g_budget = OPL_TURN_BUDGET;
    if (g_opl_stream.state == DOOM_STREAM_RUNNING) {
        wasmos_audio_render(&g_opl_stream.audio);
    }
}

void doom_opl_no_sound(int32_t code) {
    opl_give_up("no sound stream", code);
}

/* ------------------------------------------------------------- the opl.h API */

opl_init_result_t OPL_Init(unsigned int port_base) {
    (void)port_base;
    g_queue = OPL_Queue_Create();
    g_frames = 0;
    g_now_us = 0;
    g_paused = 0;
    g_pause_offset = 0;
    OPL3_Reset(&g_chip, OPL_RATE);
    memset(&g_opl_stream, 0, sizeof(g_opl_stream));
    g_opl_stream.on_running = opl_stream_running;
    g_opl_stream.on_failed = opl_stream_failed;
    g_opl_state = OPL_WAITING;
    return OPL_INIT_OPL3;
}

void OPL_Shutdown(void) {
    if (g_opl_stream.state != DOOM_STREAM_OFF) {
        doom_stream_close(&g_opl_stream);
    }
    if (g_queue != NULL) {
        OPL_Queue_Destroy(g_queue);
        g_queue = NULL;
    }
    g_opl_state = OPL_OFF;
}

/* The stream always runs at OPL_RATE; the engine's snd_samplerate is the
 * effects mixer's business. */
void OPL_SetSampleRate(unsigned int rate) {
    (void)rate;
}

void OPL_WriteRegister(int reg, int value) {
    switch (reg) {
    case OPL_REG_TIMER1:
    case OPL_REG_TIMER2:
    case OPL_REG_TIMER_CTRL:
        break;
    default:
        OPL3_WriteRegBuffered(&g_chip, (uint16_t)reg, (uint8_t)value);
        break;
    }
}

/* One bank's operator and low registers as DMX cleared them: every operator
 * silent (level 0x3f), the rest of the operator registers and the low
 * registers 0x01..0x3f zero. The operator loops reach one register past the
 * operator range, as DMX's did. */
static void opl_clear_bank(int base) {
    for (int r = OPL_REGS_LEVEL; r <= OPL_REGS_LEVEL + OPL_NUM_OPERATORS; ++r) {
        OPL_WriteRegister(base | r, 0x3f);
    }
    for (int r = OPL_REGS_ATTACK; r <= OPL_REGS_WAVEFORM + OPL_NUM_OPERATORS; ++r) {
        OPL_WriteRegister(base | r, 0x00);
    }
    for (int r = 1; r < OPL_REGS_LEVEL; ++r) {
        OPL_WriteRegister(base | r, 0x00);
    }
}

/* The register initialisation of DMX, in its order, as chocolate-doom's opl.c
 * performs it: the first bank cleared, waveform selection enabled, in OPL3
 * mode the OPL3 bank enabled and cleared (which clears the enable bit again),
 * the keyboard split (note select) set, and the OPL3 bank enabled for good. */
void OPL_InitRegisters(int opl3) {
    opl_clear_bank(0x000);
    OPL_WriteRegister(OPL_REG_WAVEFORM_ENABLE, 0x20);
    if (opl3) {
        OPL_WriteRegister(OPL_REG_NEW, 0x01);
        opl_clear_bank(0x100);
    }
    OPL_WriteRegister(OPL_REG_FM_MODE, 0x40);
    if (opl3) {
        OPL_WriteRegister(OPL_REG_NEW, 0x01);
    }
}

void OPL_SetCallback(uint64_t us, opl_callback_t callback, void* data) {
    OPL_Queue_Push(g_queue, callback, data, g_now_us - g_pause_offset + us);
}

void OPL_ClearCallbacks(void) {
    OPL_Queue_Clear(g_queue);
}

void OPL_AdjustCallbacks(float factor) {
    /* Queued times are on the unpaused timebase (OPL_SetCallback), so they are
     * rescaled around the present on that timebase. opl_sdl.c passes the
     * paused-inclusive time, which after a pause puts the present past every
     * entry and converts a negative offset to an unsigned one. */
    OPL_Queue_AdjustCallbacks(g_queue, g_now_us - g_pause_offset, factor);
}

void OPL_SetPaused(int paused) {
    g_paused = paused;
}

void OPL_Lock(void) {}

void OPL_Unlock(void) {}

/* -------------------------------- helpers chocolate-doom has and the engine lacks */

/* Chocolate-doom's text replacement; Doom on WASMOS loads no DeHackEd patches,
 * so every string stands as it is. */
const char* DEH_String(const char* s) {
    return s;
}

FILE* M_fopen(const char* filename, const char* mode) {
    return fopen(filename, mode);
}

int M_remove(const char* path) {
    return remove(path);
}

void I_Error(char* error, ...);

void* I_Realloc(void* ptr, size_t size) {
    void* grown = realloc(ptr, size);
    if (size != 0 && grown == NULL) {
        I_Error("I_Realloc: failed on reallocation of %zu bytes", size);
    }
    return grown;
}
