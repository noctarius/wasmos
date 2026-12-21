/* audio_client.h - client side of the `audio` protocol for C guests
 * (docs/architecture/39-audio.md); the C face of src/libc/zig/audio.zig, and
 * the two must stay in step.
 *
 * A stream's ring and its open descriptor are transfer buffers the CLIENT owns
 * and lends to the audio service; the ring is a wasmos/ringbuf.h ring the
 * client produces into and the service consumes. Every request is
 * asynchronous: a *_start call returns the future of its reply through the
 * caller's event loop, and wasmos_audio_result() reads the settled outcome.
 * The service sends AUDIO_IPC_SPACE (arg0 = stream id) whenever it took data
 * from the ring; a producer that found the ring full waits for that, never
 * polls. A ring dies with its owner: close only once wasmos_audio_queued()
 * reaches 0 if the tail must be heard.
 *
 * Card-clocked rendering: a source with its own timeline (a synthesizer, a
 * decoder, a game's mixer) adds its stream to a wasmos_audio_renderer_t, which
 * owns the loop's AUDIO_IPC_SPACE handler and, on each announcement, asks the
 * stream's fill function for exactly the frames that fit below the stream's
 * fill target. Production then follows the frames the card has played, never
 * the app's own pace. The service announces space only after taking data, so
 * the producer calls wasmos_audio_render() itself after START, and again
 * whenever it has data after rendering none.
 *
 * Header-only, like the rest of libsys. */
#ifndef WASMOS_AUDIO_CLIENT_H
#define WASMOS_AUDIO_CLIENT_H

#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/ringbuf.h"
#include "wasmos_driver_abi.h"

typedef struct wasmos_audio_stream wasmos_audio_stream_t;

/* A stream's fill function: write at most `frames` frames with
 * wasmos_audio_write(). Fewer is allowed (the source has no more yet). */
typedef void (*wasmos_audio_fill_fn)(void* user, wasmos_audio_stream_t* s, uint32_t frames);

struct wasmos_audio_stream {
    int32_t service;
    int32_t reply_endpoint;
    int32_t id;            /* named by the OPEN answer; -1 before it */
    uint32_t period_bytes; /* bytes of the stream's format per device period */
    uint32_t frame_bytes;
    int32_t ring_bid;
    int32_t ring_borrow;
    int32_t desc_bid;
    wasmos_ringbuf_t ring;
    wasmos_sys_wasm_ipc_future_t request;
    int32_t request_type; /* the request in flight, for wasmos_audio_result */
    /* From the last POSITION answer, at the stream's rate: frames the card
     * has played (free-running) and frames in flight below the service. */
    uint32_t played;
    uint32_t latency;
    /* Renderer membership (wasmos_audio_render_add). */
    wasmos_audio_stream_t* render_next;
    wasmos_audio_fill_fn fill;
    void* fill_user;
    uint32_t fill_target;
};

/* The AUDIO_IPC_SPACE handler of one event loop, rendering every stream added
 * to it. A loop has one handler per message type, so an app with several
 * streams on one loop adds them all to one renderer. */
typedef struct {
    wasmos_audio_stream_t* head;
} wasmos_audio_renderer_t;

static inline uint32_t wasmos_audio_frame_bytes(uint32_t format, uint32_t channels) {
    if (channels != 1u && channels != 2u)
        return 0u;
    if (format == WASMOS_AUDIO_FMT_U8)
        return channels;
    if (format == WASMOS_AUDIO_FMT_S16LE)
        return 2u * channels;
    return 0u;
}

/* Acquire and format the ring (`capacity` data bytes, a power of two) and the
 * open descriptor, and lend both to `service`. Nothing is sent. Returns 0, or
 * WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT / WASMOS_ERR_AUDIO_BAD_RING; call
 * wasmos_audio_release() either way. */
static inline int32_t wasmos_audio_prepare(wasmos_audio_stream_t* s, int32_t service,
                                           int32_t reply_endpoint, uint32_t format,
                                           uint32_t channels, uint32_t rate, uint32_t capacity) {
    wasmos_audio_stream_open_t desc;
    uint32_t bytes = wasmos_ringbuf_bytes_for(capacity);
    __builtin_memset(s, 0, sizeof(*s));
    s->service = service;
    s->reply_endpoint = reply_endpoint;
    s->id = -1;
    s->ring_bid = -1;
    s->desc_bid = -1;
    s->frame_bytes = wasmos_audio_frame_bytes(format, channels);
    if (s->frame_bytes == 0u)
        return WASMOS_ERR_AUDIO_UNSUPPORTED_FORMAT;
    s->ring_bid = wasmos_xfer_buffer_acquire((int32_t)bytes);
    if (s->ring_bid < 0)
        return WASMOS_ERR_AUDIO_BAD_RING;
    int32_t base = wasmos_xfer_buffer_map(s->ring_bid);
    if (base < 0 ||
        wasmos_ringbuf_init(&s->ring, (void*)(uintptr_t)(uint32_t)base, bytes, capacity) != 0)
        return WASMOS_ERR_AUDIO_BAD_RING;
    s->ring_borrow = wasmos_xfer_buffer_borrow(
        service, s->ring_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (s->ring_borrow < 0)
        return WASMOS_ERR_AUDIO_BAD_RING;
    __builtin_memset(&desc, 0, sizeof(desc));
    desc.version = (uint16_t)WASMOS_AUDIO_STREAM_OPEN_VERSION;
    desc.bytes = (uint16_t)sizeof(desc);
    desc.direction = WASMOS_AUDIO_DIR_PLAYBACK;
    desc.sample_format = format;
    desc.channels = channels;
    desc.rate = rate;
    desc.ring_buffer_id = (uint32_t)s->ring_bid;
    desc.ring_borrow_id = (uint32_t)s->ring_borrow;
    desc.ring_bytes = bytes;
    s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
    if (s->desc_bid < 0 ||
        wasmos_xfer_buffer_write(s->desc_bid, &desc, (int32_t)sizeof(desc), 0) != 0 ||
        wasmos_xfer_buffer_borrow(service, s->desc_bid, WASMOS_BUFFER_GRANT_READ) < 0)
        return WASMOS_ERR_AUDIO_BAD_DESCRIPTOR;
    return 0;
}

static inline wasmos_future_t* wasmos_audio__send(wasmos_audio_stream_t* s,
                                                  wasmos_sys_event_loop_t* loop, int32_t type,
                                                  int32_t a0, int32_t a1, int32_t a2) {
    wasmos_sys_wasm_ipc_future_init(&s->request, 0, 0);
    s->request_type = type;
    return wasmos_sys_wasm_ipc_future_send(
        loop, &s->request, s->service, s->reply_endpoint, type, a0, a1, a2, 0, 0);
}

static inline wasmos_future_t* wasmos_audio_open_start(wasmos_audio_stream_t* s,
                                                       wasmos_sys_event_loop_t* loop) {
    return wasmos_audio__send(
        s, loop, AUDIO_IPC_OPEN_REQ, s->desc_bid, 0, (int32_t)sizeof(wasmos_audio_stream_open_t));
}

static inline wasmos_future_t* wasmos_audio_start_start(wasmos_audio_stream_t* s,
                                                        wasmos_sys_event_loop_t* loop) {
    return wasmos_audio__send(s, loop, AUDIO_IPC_START_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_audio_stop_start(wasmos_audio_stream_t* s,
                                                       wasmos_sys_event_loop_t* loop) {
    return wasmos_audio__send(s, loop, AUDIO_IPC_STOP_REQ, s->id, 0, 0);
}

static inline wasmos_future_t* wasmos_audio_close_start(wasmos_audio_stream_t* s,
                                                        wasmos_sys_event_loop_t* loop) {
    return wasmos_audio__send(s, loop, AUDIO_IPC_CLOSE_REQ, s->id, 0, 0);
}

/* AUDIO_IPC_SET_STREAM_VOLUME_REQ: this stream's own volume, 0..65536 (Q16,
 * 65536 = unity), applied before the master volume. */
static inline wasmos_future_t* wasmos_audio_set_volume_start(wasmos_audio_stream_t* s,
                                                             wasmos_sys_event_loop_t* loop,
                                                             uint32_t volume) {
    return wasmos_audio__send(s, loop, AUDIO_IPC_SET_STREAM_VOLUME_REQ, s->id, (int32_t)volume, 0);
}

/* AUDIO_IPC_POSITION_REQ; wasmos_audio_result() then fills `played` and
 * `latency`. */
static inline wasmos_future_t* wasmos_audio_position_start(wasmos_audio_stream_t* s,
                                                           wasmos_sys_event_loop_t* loop) {
    return wasmos_audio__send(s, loop, AUDIO_IPC_POSITION_REQ, s->id, 0, 0);
}

/* The settled request's outcome: 0, or the packed WASMOS_ERR_AUDIO_* code.
 * An OPEN answer also records the stream id and period bytes; a POSITION
 * answer records `played` and `latency`. */
static inline int32_t wasmos_audio_result(wasmos_audio_stream_t* s) {
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&s->request);
    if (reply == 0)
        return WASMOS_ERR_AUDIO_BAD_STATE;
    if (reply->type == AUDIO_IPC_ERROR)
        return reply->arg0 < 0 ? (int32_t)reply->arg0 : WASMOS_ERR_AUDIO_BAD_STATE;
    if (reply->type != AUDIO_IPC_RESP)
        return WASMOS_ERR_AUDIO_BAD_STATE;
    if (s->request_type == AUDIO_IPC_OPEN_REQ && s->id < 0) {
        s->id = (int32_t)reply->arg1;
        s->period_bytes = (uint32_t)reply->arg2;
    } else if (s->request_type == AUDIO_IPC_POSITION_REQ) {
        s->played = (uint32_t)reply->arg1;
        s->latency = (uint32_t)reply->arg2;
    }
    return 0;
}

/* Copy whole frames of src into the ring; returns the bytes taken. */
static inline uint32_t wasmos_audio_write(wasmos_audio_stream_t* s, const void* src, uint32_t len) {
    uint32_t room = wasmos_ringbuf_free(&s->ring);
    if (room > len)
        room = len;
    room -= room % s->frame_bytes;
    return room ? wasmos_ringbuf_write(&s->ring, src, room) : 0u;
}

/* Bytes the service has not taken yet. */
static inline uint32_t wasmos_audio_queued(const wasmos_audio_stream_t* s) {
    return wasmos_ringbuf_used(&s->ring);
}

/* Ask the fill function for the frames that fit below the fill target and in
 * the ring. A stream with no fill function, or at its target, renders nothing. */
static inline void wasmos_audio_render(wasmos_audio_stream_t* s) {
    uint32_t queued;
    uint32_t frames;
    uint32_t room;
    if (s->fill == 0 || s->frame_bytes == 0u)
        return;
    queued = wasmos_ringbuf_used(&s->ring) / s->frame_bytes;
    if (queued >= s->fill_target)
        return;
    frames = s->fill_target - queued;
    room = wasmos_ringbuf_free(&s->ring) / s->frame_bytes;
    if (frames > room)
        frames = room;
    if (frames > 0u)
        s->fill(s->fill_user, s, frames);
}

static inline void wasmos_audio__on_space(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_audio_renderer_t* r = (wasmos_audio_renderer_t*)user;
    for (wasmos_audio_stream_t* s = r ? r->head : 0; s != 0; s = s->render_next) {
        if (s->id == (int32_t)msg->arg0 && s->service == (int32_t)msg->source) {
            wasmos_audio_render(s);
            return;
        }
    }
}

/* Take over the loop's AUDIO_IPC_SPACE handler. 0, or
 * WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL when the loop's handler table is full. */
static inline int32_t wasmos_audio_renderer_register(wasmos_audio_renderer_t* r,
                                                     wasmos_sys_event_loop_t* loop) {
    return wasmos_sys_event_register(loop, AUDIO_IPC_SPACE, wasmos_audio__on_space, r);
}

static inline void wasmos_audio_render_remove(wasmos_audio_renderer_t* r,
                                              wasmos_audio_stream_t* s) {
    wasmos_audio_stream_t** link = &r->head;
    while (*link != 0) {
        if (*link == s) {
            *link = s->render_next;
            break;
        }
        link = &(*link)->render_next;
    }
    s->render_next = 0;
    s->fill = 0;
}

/* Render `s` on its space announcements: `fill` is asked for the frames that
 * keep at most `target_frames` frames queued. Add a stream after
 * wasmos_audio_prepare(), which clears it, and remove it before preparing it
 * again. */
static inline void wasmos_audio_render_add(wasmos_audio_renderer_t* r, wasmos_audio_stream_t* s,
                                           wasmos_audio_fill_fn fill, void* user,
                                           uint32_t target_frames) {
    wasmos_audio_render_remove(r, s);
    s->fill = fill;
    s->fill_user = user;
    s->fill_target = target_frames;
    s->render_next = r->head;
    r->head = s;
}

/* Release both buffers, revoking the service's borrows and its ring window. */
static inline void wasmos_audio_release(wasmos_audio_stream_t* s) {
    if (s->desc_bid > 0)
        (void)wasmos_xfer_buffer_release(s->desc_bid);
    if (s->ring_bid > 0)
        (void)wasmos_xfer_buffer_release(s->ring_bid);
    s->desc_bid = -1;
    s->ring_bid = -1;
}

#endif
