/* midi_client.h - client side of the `midi` protocol for C guests
 * (docs/architecture/39-audio.md, "Music"); the C face of src/libc/zig/midi.zig,
 * and the two must stay in step.
 *
 * Find the service with wasmos_sys_svc_watch on class "midi" (WASMOS_MIDI_CLASS).
 * Every request is asynchronous: a *_start call returns the future of its reply
 * through the caller's event loop, and wasmos_midi_result() reads the settled
 * outcome. The futures match replies by request id, so the reply endpoint must
 * be the caller's own, never a service endpoint that also takes requests.
 *
 * OPEN lends the service a transfer buffer this client owns, holding the
 * Standard MIDI File; the service copies it before answering, and
 * wasmos_midi_result() gives the buffer back. A song that played out is
 * announced with MIDI_IPC_END (arg0 = song id).
 *
 * Header-only, like the rest of libsys. */
#ifndef WASMOS_MIDI_CLIENT_H
#define WASMOS_MIDI_CLIENT_H

#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"

typedef struct {
    int32_t service;
    int32_t reply_endpoint;
    int32_t id; /* named by the OPEN answer; -1 before it */
    int32_t file_bid;
    int32_t request_type;
    /* From the last POSITION answer: where the song stands and its length,
     * in milliseconds. */
    uint32_t position_ms;
    uint32_t length_ms;
    wasmos_sys_wasm_ipc_future_t request;
} wasmos_midi_song_t;

static inline wasmos_future_t* wasmos_midi__send(wasmos_midi_song_t* s,
                                                 wasmos_sys_event_loop_t* loop, int32_t type,
                                                 int32_t a0, int32_t a1, int32_t a2) {
    wasmos_sys_wasm_ipc_future_init(&s->request, 0, 0);
    s->request_type = type;
    return wasmos_sys_wasm_ipc_future_send(
        loop, &s->request, s->service, s->reply_endpoint, type, a0, a1, a2, 0, 0);
}

/* Give the file buffer back (the service holds nothing of it once OPEN is
 * answered). */
static inline void wasmos_midi_release(wasmos_midi_song_t* s) {
    if (s->file_bid > 0)
        (void)wasmos_xfer_buffer_release(s->file_bid);
    s->file_bid = -1;
}

/* MIDI_IPC_OPEN_REQ: lend `service` a buffer holding the `len` bytes of
 * `file`. NULL when the buffer could not be acquired, filled or lent. */
static inline wasmos_future_t* wasmos_midi_open_start(wasmos_midi_song_t* s,
                                                      wasmos_sys_event_loop_t* loop,
                                                      int32_t service, int32_t reply_endpoint,
                                                      const void* file, uint32_t len) {
    __builtin_memset(s, 0, sizeof(*s));
    s->service = service;
    s->reply_endpoint = reply_endpoint;
    s->id = -1;
    s->file_bid = wasmos_xfer_buffer_acquire((int32_t)len);
    if (s->file_bid < 0) {
        s->file_bid = -1;
        return 0;
    }
    if (wasmos_xfer_buffer_write(s->file_bid, file, (int32_t)len, 0) != 0 ||
        wasmos_xfer_buffer_borrow(service, s->file_bid, WASMOS_BUFFER_GRANT_READ) < 0) {
        wasmos_midi_release(s);
        return 0;
    }
    return wasmos_midi__send(s, loop, MIDI_IPC_OPEN_REQ, s->file_bid, 0, (int32_t)len);
}

static inline wasmos_future_t* wasmos_midi_play_start(wasmos_midi_song_t* s,
                                                      wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_PLAY_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_midi_stop_start(wasmos_midi_song_t* s,
                                                      wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_STOP_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_midi_pause_start(wasmos_midi_song_t* s,
                                                       wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_PAUSE_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_midi_resume_start(wasmos_midi_song_t* s,
                                                        wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_RESUME_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_midi_loop_start(wasmos_midi_song_t* s,
                                                      wasmos_sys_event_loop_t* loop, int loop_on) {
    return wasmos_midi__send(s, loop, MIDI_IPC_LOOP_REQ, s->id, loop_on ? 1 : 0, 0);
}

/* The song's volume, 0..65536 (Q16, 65536 = unity). */
static inline wasmos_future_t*
wasmos_midi_volume_start(wasmos_midi_song_t* s, wasmos_sys_event_loop_t* loop, uint32_t volume) {
    return wasmos_midi__send(s, loop, MIDI_IPC_VOLUME_REQ, s->id, (int32_t)volume, 0);
}

/* MIDI_IPC_SEEK_REQ: continue at `ms` milliseconds from the start. */
static inline wasmos_future_t* wasmos_midi_seek_start(wasmos_midi_song_t* s,
                                                      wasmos_sys_event_loop_t* loop, uint32_t ms) {
    return wasmos_midi__send(
        s, loop, MIDI_IPC_SEEK_REQ, s->id, (int32_t)(ms > INT32_MAX ? INT32_MAX : ms), 0);
}

/* MIDI_IPC_POSITION_REQ; wasmos_midi_result then fills position_ms and
 * length_ms. */
static inline wasmos_future_t* wasmos_midi_position_start(wasmos_midi_song_t* s,
                                                          wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_POSITION_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_midi_close_start(wasmos_midi_song_t* s,
                                                       wasmos_sys_event_loop_t* loop) {
    return wasmos_midi__send(s, loop, MIDI_IPC_CLOSE_REQ, s->id, 0, 0);
}

/* Whether `msg` is MIDI_IPC_END for this song, from its service: the song
 * played out and is rewound. */
static inline int wasmos_midi_is_end(const wasmos_midi_song_t* s, const wasmos_ipc_message_t* msg) {
    return msg->type == MIDI_IPC_END && (int32_t)msg->arg0 == s->id &&
           (int32_t)msg->source == s->service;
}

/* The settled request's outcome: 0, or the packed WASMOS_ERR_MIDI_* code. An
 * OPEN answer records the song id and gives the file buffer back; a POSITION
 * answer records position_ms and length_ms. */
static inline int32_t wasmos_midi_result(wasmos_midi_song_t* s) {
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&s->request);
    if (s->request_type == MIDI_IPC_OPEN_REQ)
        wasmos_midi_release(s);
    if (reply == 0)
        return WASMOS_ERR_MIDI_BAD_STATE;
    if (reply->type == MIDI_IPC_ERROR)
        return reply->arg0 < 0 ? (int32_t)reply->arg0 : WASMOS_ERR_MIDI_BAD_STATE;
    if (reply->type != MIDI_IPC_RESP)
        return WASMOS_ERR_MIDI_BAD_STATE;
    if (s->request_type == MIDI_IPC_OPEN_REQ)
        s->id = (int32_t)reply->arg1;
    if (s->request_type == MIDI_IPC_POSITION_REQ) {
        s->position_ms = (uint32_t)reply->arg1;
        s->length_ms = (uint32_t)reply->arg2;
    }
    return 0;
}

#endif
