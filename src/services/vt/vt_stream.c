/* vt_stream.c - a pseudo slot's output stream (vt_stream.h). */
#include "vt_stream.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/vt_pty.h"

/* The backlog's first allocation; it doubles from there up to
 * VT_PTY_BACKLOG_MAX. */
#define VT_STREAM_BACKLOG_MIN 4096u

/* Input bytes translated per step of vt_stream_output: at most twice as many
 * come out (ONLCR), which bounds the stack the translation takes. */
#define VT_STREAM_CHUNK 128u

void vt_stream_init(vt_stream_t* stream) {
    memset(stream, 0, sizeof(*stream));
}

void vt_stream_destroy(vt_stream_t* stream) {
    free(stream->backlog);
    vt_stream_init(stream);
}

int32_t vt_stream_attach(vt_stream_t* stream, void* base, uint32_t region_bytes) {
    stream->attached = 0;
    int32_t rc = wasmos_ringbuf_attach(&stream->ring, base, region_bytes);
    if (rc != 0) {
        return rc;
    }
    stream->attached = 1;
    return 0;
}

void vt_stream_detach(vt_stream_t* stream) {
    stream->attached = 0;
}

uint32_t vt_stream_pending(const vt_stream_t* stream) {
    return stream->len - stream->head;
}

/* Make room for `need` more bytes at the backlog's end: the waiting bytes
 * move to the block's start, and the block grows when they still do not
 * leave room. Returns 0 when it cannot grow. */
static int vt_stream_reserve(vt_stream_t* stream, uint32_t need) {
    uint32_t pending = vt_stream_pending(stream);
    if (stream->len + need <= stream->cap) {
        return 1;
    }
    if (stream->head != 0u) {
        memmove(stream->backlog, stream->backlog + stream->head, pending);
        stream->head = 0u;
        stream->len = pending;
        if (pending + need <= stream->cap) {
            return 1;
        }
    }
    uint32_t cap = stream->cap ? stream->cap : VT_STREAM_BACKLOG_MIN;
    while (cap < pending + need) {
        cap *= 2u;
    }
    uint8_t* grown = (uint8_t*)realloc(stream->backlog, cap);
    if (!grown) {
        return 0;
    }
    stream->backlog = grown;
    stream->cap = cap;
    return 1;
}

/* Append to the backlog, up to VT_PTY_BACKLOG_MAX waiting bytes; what does not
 * fit, or what arrives while earlier drops are unreported, is dropped.
 * TODO(#1206): nothing stalls the writing program, so output printed faster
 * than the master drains it is lost past the backlog (reported, not silent). */
static void vt_stream_queue(vt_stream_t* stream, const uint8_t* bytes, uint32_t len) {
    uint32_t pending = vt_stream_pending(stream);
    uint32_t room = pending < VT_PTY_BACKLOG_MAX ? VT_PTY_BACKLOG_MAX - pending : 0u;
    /* Once output is lost, everything up to the report is: the report then
     * stands exactly where the gap is. */
    uint32_t take = stream->dropped ? 0u : (len < room ? len : room);
    if (take != 0u && !vt_stream_reserve(stream, take)) {
        take = 0u;
    }
    if (take != 0u) {
        memcpy(stream->backlog + stream->len, bytes, take);
        stream->len += take;
    }
    if (take < len) {
        uint32_t lost = len - take;
        stream->dropped =
            stream->dropped + lost < stream->dropped ? UINT32_MAX : stream->dropped + lost;
        if (stream->attached) {
            wasmos_ringbuf_set_flags(&stream->ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
        }
    }
}

/* Move waiting bytes into the ring; returns how many moved. */
static uint32_t vt_stream_drain(vt_stream_t* stream) {
    uint32_t pending = vt_stream_pending(stream);
    if (pending == 0u) {
        return 0u;
    }
    uint32_t n = wasmos_ringbuf_write(&stream->ring, stream->backlog + stream->head, pending);
    stream->head += n;
    if (stream->head == stream->len) {
        stream->head = 0u;
        stream->len = 0u;
    }
    return n;
}

uint32_t vt_stream_flush(vt_stream_t* stream) {
    if (!stream->attached) {
        return 0u;
    }
    uint32_t total = 0u;
    for (;;) {
        total += vt_stream_drain(stream);
        if (vt_stream_pending(stream) == 0u && stream->dropped != 0u) {
            /* The report goes in the gap, past the cap: it is one short line. */
            char line[64];
            int n = snprintf(line,
                             sizeof(line),
                             "\r\n[vt: %u bytes of output dropped]\r\n",
                             (unsigned)stream->dropped);
            if (n > 0 && (uint32_t)n < sizeof(line) && vt_stream_reserve(stream, (uint32_t)n)) {
                memcpy(stream->backlog + stream->len, line, (uint32_t)n);
                stream->len += (uint32_t)n;
                stream->dropped = 0u;
                continue;
            }
            break;
        }
        if (vt_stream_pending(stream) == 0u) {
            break;
        }
        /* Still waiting: arm the wait for room, then look once more, since
         * the consumer may have freed room before it could see the wait. */
        if (wasmos_ringbuf_arm_space(&stream->ring) == 0u) {
            break;
        }
    }
    return total;
}

uint32_t vt_stream_output(vt_stream_t* stream, const uint8_t* bytes, uint32_t len) {
    uint32_t total = 0u;
    uint8_t chunk[2u * VT_STREAM_CHUNK];
    while (len != 0u) {
        uint32_t step = len < VT_STREAM_CHUNK ? len : VT_STREAM_CHUNK;
        uint32_t n = 0u;
        for (uint32_t i = 0; i < step; ++i) {
            if (bytes[i] == '\n') {
                chunk[n++] = '\r';
            }
            chunk[n++] = bytes[i];
        }
        bytes += step;
        len -= step;
        uint32_t direct = 0u;
        /* Straight into the ring while nothing waits ahead of it, so output
         * never overtakes the backlog. */
        if (stream->attached && vt_stream_pending(stream) == 0u && stream->dropped == 0u) {
            direct = wasmos_ringbuf_write(&stream->ring, chunk, n);
            total += direct;
        }
        if (direct < n) {
            vt_stream_queue(stream, chunk + direct, n - direct);
            total += vt_stream_flush(stream);
        }
    }
    return total;
}
