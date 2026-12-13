/* gfx_events.h - pulling a window owner's events from the compositor.
 *
 * The compositor queues a client's window events and tells it once that it
 * has some (GFX_IPC_EVENTS_PENDING); the client fetches them in batches into a
 * transfer buffer it owns and has lent the compositor with WRITE
 * (GFX_IPC_FETCH_EVENTS), and fetches again while the reply says more are
 * queued (docs/architecture/20-graphics-framebuffer-and-compositor.md, "Event
 * Delivery"). A wasmos_gfx_events_t does that on an event loop and hands each
 * event to a callback, oldest first.
 *
 * One per endpoint that owns windows: it registers the loop's
 * GFX_IPC_EVENTS_PENDING handler, and its fetches leave from that endpoint, the
 * one the compositor queues the events for. Nothing blocks: a fetch is an
 * intent on the loop (wasmos_sys_intent_send), whose reply the loop accepts
 * only from the compositor's endpoint. */
#ifndef WASMOS_LIBSYS_GFX_EVENTS_H
#define WASMOS_LIBSYS_GFX_EVENTS_H

#include <stdint.h>
#include "wasmos/api.h"
#include "wasmos/gfx_ipc.h"
#include "wasmos/libsys.h"

/* Records one fetch takes at most: the size of the event buffer. */
#define WASMOS_GFX_EVENT_BATCH 32

typedef void (*wasmos_gfx_event_cb_t)(void* user, const gfx_event_record_t* ev);

typedef struct {
    wasmos_sys_event_loop_t* loop;
    /* The endpoint the events are queued for; fetches leave from it. */
    int32_t endpoint;
    /* The compositor's endpoint, -1 until wasmos_gfx_events_bind. */
    int32_t gfx_endpoint;
    /* The event buffer this client owns and has lent the compositor WRITE;
     * 0 when there is none. */
    int32_t buffer_id;
    /* A fetch is waiting for its reply: at most one at a time, so the buffer
     * is never written by two fetches at once. */
    int32_t in_flight;
    wasmos_gfx_event_cb_t on_event;
    void* user;
} wasmos_gfx_events_t;

static inline void wasmos_gfx_events_fetch(wasmos_gfx_events_t* ev);

static inline void wasmos_gfx_events_on_fetched(void* user, const wasmos_ipc_message_t* reply) {
    wasmos_gfx_events_t* ev = (wasmos_gfx_events_t*)user;
    gfx_event_record_t records[WASMOS_GFX_EVENT_BATCH];
    ev->in_flight = 0;
    /* A buffer released while the fetch was out (unbind) holds nothing of
     * this client's any more. */
    if (ev->buffer_id <= 0 || reply->type != GFX_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE)
        return;
    int32_t n = reply->arg1;
    if (n < 0)
        n = 0;
    if (n > WASMOS_GFX_EVENT_BATCH)
        n = WASMOS_GFX_EVENT_BATCH;
    if (n > 0 && wasmos_xfer_buffer_read(
                     ev->buffer_id, records, n * (int32_t)sizeof(gfx_event_record_t), 0) < 0)
        n = 0;
    /* Fetched before the events are handed on: a handler may run the loop's
     * other work, and the queue keeps filling meanwhile. */
    if (reply->arg2 > 0)
        wasmos_gfx_events_fetch(ev);
    for (int32_t i = 0; i < n; ++i)
        ev->on_event(ev->user, &records[i]);
}

/* Fetch the queued events unless a fetch is already out or there is no
 * buffer. A failed send leaves nothing out; the next notification retries. */
static inline void wasmos_gfx_events_fetch(wasmos_gfx_events_t* ev) {
    if (ev->in_flight || ev->buffer_id <= 0 || ev->gfx_endpoint < 0)
        return;
    if (wasmos_sys_intent_send(ev->loop,
                               ev->gfx_endpoint,
                               ev->endpoint,
                               GFX_IPC_FETCH_EVENTS,
                               ev->buffer_id,
                               0,
                               WASMOS_GFX_EVENT_BATCH * (int32_t)sizeof(gfx_event_record_t),
                               0,
                               wasmos_gfx_events_on_fetched,
                               ev,
                               0) == 0)
        ev->in_flight = 1;
}

/* GFX_IPC_EVENTS_PENDING. Only the compositor's: from anyone else it is not
 * one, though acting on it would only cost a fetch. */
static inline void wasmos_gfx_events_on_pending(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_gfx_events_t* ev = (wasmos_gfx_events_t*)user;
    if (ev->gfx_endpoint < 0 || (int32_t)msg->source != ev->gfx_endpoint)
        return;
    wasmos_gfx_events_fetch(ev);
}

/* Set up `ev` to pull the events queued for `endpoint` (the receiver or an
 * endpoint of `loop`) and hand each to on_event(user, record). Registers the
 * loop's GFX_IPC_EVENTS_PENDING handler. on_event must not destroy `ev`; tear
 * it down from the loop's next pass. Returns 0, or -1 for a missing argument
 * or a full handler table. */
static inline int32_t wasmos_gfx_events_init(wasmos_gfx_events_t* ev, wasmos_sys_event_loop_t* loop,
                                             int32_t endpoint, wasmos_gfx_event_cb_t on_event,
                                             void* user) {
    if (!ev || !loop || !on_event || endpoint < 0)
        return -1;
    ev->loop = loop;
    ev->endpoint = endpoint;
    ev->gfx_endpoint = -1;
    ev->buffer_id = 0;
    ev->in_flight = 0;
    ev->on_event = on_event;
    ev->user = user;
    return wasmos_sys_event_register(
        loop, GFX_IPC_EVENTS_PENDING, wasmos_gfx_events_on_pending, ev);
}

/* Release the event buffer, which revokes the compositor's grant on it. */
static inline void wasmos_gfx_events_unbind(wasmos_gfx_events_t* ev) {
    if (!ev)
        return;
    if (ev->buffer_id > 0)
        (void)wasmos_xfer_buffer_release(ev->buffer_id);
    ev->buffer_id = 0;
    ev->gfx_endpoint = -1;
}

/* The compositor is at `gfx_endpoint`: own an event buffer, lend it the
 * compositor WRITE, and fetch whatever is already queued. A rebind (a
 * restarted compositor) releases the previous buffer first. Returns 0, or the
 * negative code acquiring or lending the buffer failed with. */
static inline int32_t wasmos_gfx_events_bind(wasmos_gfx_events_t* ev, int32_t gfx_endpoint) {
    if (!ev || gfx_endpoint < 0)
        return WASMOS_INVAL;
    wasmos_gfx_events_unbind(ev);
    const int32_t bid =
        wasmos_xfer_buffer_acquire(WASMOS_GFX_EVENT_BATCH * (int32_t)sizeof(gfx_event_record_t));
    if (bid <= 0)
        return bid < 0 ? bid : WASMOS_NOMEM;
    const int32_t borrow = wasmos_xfer_buffer_borrow(gfx_endpoint, bid, WASMOS_BUFFER_GRANT_WRITE);
    if (borrow <= 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return borrow < 0 ? borrow : WASMOS_INVAL;
    }
    ev->buffer_id = bid;
    ev->gfx_endpoint = gfx_endpoint;
    ev->in_flight = 0;
    wasmos_gfx_events_fetch(ev);
    return 0;
}

#endif
