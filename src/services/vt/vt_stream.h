/* vt_stream.h - a pseudo slot's output stream (docs/architecture/19-virtual-terminal.md,
 * "Pseudo Slots", and wasmos/vt_pty.h).
 *
 * The vt produces a pseudo slot's output, unparsed, into a byte ring its
 * master owns and consumes (wasmos/ringbuf.h). Bytes the ring has no room
 * for wait in a backlog on the vt's heap, in order, up to VT_PTY_BACKLOG_MAX
 * bytes; the producer then arms the ring's space wait, and a later flush --
 * when the master reports room -- moves them on. Output arriving while the
 * backlog is full is dropped and counted in the program's bytes, before
 * ONLCR: the ring's WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED flag is raised, and
 * once the backlog has drained a line naming the bytes lost is written in
 * their place. A write never waits: the vt serves every slot from one thread.
 *
 * Output written before a ring is attached waits in the backlog the same
 * way and reaches the ring when it is attached; a loss before then raises
 * the flag at the attach.
 *
 * No IPC and no host calls: mapping the ring and ringing doorbells is the
 * caller's. The stream holds no lock; the vt is single-threaded. */
#ifndef WASMOS_VT_STREAM_H
#define WASMOS_VT_STREAM_H

#include <stdint.h>

#include "wasmos/ringbuf.h"

typedef struct {
    wasmos_ringbuf_t ring; /* valid while `attached` */
    uint8_t attached;
    /* Output waiting for room: backlog[head, len) of a `cap`-byte heap block. */
    uint8_t* backlog;
    uint32_t head;
    uint32_t len;
    uint32_t cap;
    /* Bytes dropped since the last report line was queued. */
    uint32_t dropped;
} vt_stream_t;

/* An empty stream with no ring. */
void vt_stream_init(vt_stream_t* stream);

/* Free the backlog and forget the ring. */
void vt_stream_destroy(vt_stream_t* stream);

/* Take the ring in [base, base + region_bytes), which its consumer has
 * initialised (wasmos_ringbuf_attach validates the header), replacing an
 * earlier one; the backlog is kept and goes to the new ring at the next
 * flush. Returns 0, or WASMOS_ERR_LIBSYS_BAD_ARGS for a region that holds no
 * valid ring, which leaves the stream without a ring. */
int32_t vt_stream_attach(vt_stream_t* stream, void* base, uint32_t region_bytes);

/* Forget the ring; output waits in the backlog from now on. */
void vt_stream_detach(vt_stream_t* stream);

/* Queue `len` bytes of a program's output, each "\n" as "\r\n" (ONLCR), and
 * move as much as fits into the ring. Returns the bytes that reached the
 * ring, so the caller knows to ring the consumer's doorbell. */
uint32_t vt_stream_output(vt_stream_t* stream, const uint8_t* bytes, uint32_t len);

/* Move the backlog into the ring as far as it fits, then the report of
 * dropped bytes once the backlog is empty; arm the ring's space wait while
 * anything is still waiting. Returns the bytes that reached the ring. */
uint32_t vt_stream_flush(vt_stream_t* stream);

/* Bytes waiting in the backlog. */
uint32_t vt_stream_pending(const vt_stream_t* stream);

#endif
