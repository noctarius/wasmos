/* Host unit test for the general SPSC ring buffer core (wasmos/ringbuf.h).
 * Exercises header init/attach validation, byte-stream write/read with
 * wraparound and flow control, occupancy queries across the 2^32 index wrap,
 * length-prefixed datagram framing, doorbell empty->non-empty edge signalling,
 * and the flags word; then page-scale size matrices, model-based fuzzing, and
 * two pthread producer/consumer runs over one region. No IPC/QEMU — both
 * parties live in this process, which still matches the contract the core
 * assumes (one producer, one consumer, one shared buffer). */

#include "wasmos/ringbuf.h"

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>

#include "test_shuffle.h"

/* Counted assertion for the high-volume tests (sweep / exhaustive / fuzz):
 * bumps a global tally so the suite can report how many checks it ran, and
 * bails to the caller's __LINE__ on failure like the rest of the file. */
static long g_checks = 0;
#define CK(cond)                                                                                   \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond))                                                                               \
            return __LINE__;                                                                       \
    } while (0)

/* Distinct (capacity, offset, size) parameterizations exercised by the size
 * matrices — the meaningful coverage figure, separate from raw check count. */
static long g_cases = 0;

#define CAP 64u /* small power-of-two capacity to force wraparound quickly */

/* Backing store for one ring: header + data, generously aligned. */
static uint8_t g_region[WASMOS_RINGBUF_HDR_BYTES + CAP] __attribute__((aligned(64)));

/* Doorbell stand-in for the transport's real notification (an IPC notify or a
 * device kick): it only counts invocations, so a case asserts on edges rather
 * than on delivery. Nothing resets the counter, so each case that uses it zeroes
 * g_notify_calls itself after installing the callback. */
static int g_notify_calls;
static void count_notify(void* user) {
    (void)user;
    g_notify_calls++;
}

static int test_bytes_for_and_layout(void) {
    if (sizeof(wasmos_ringbuf_hdr_t) != 64u)
        return __LINE__;
    if (wasmos_ringbuf_bytes_for(CAP) != WASMOS_RINGBUF_HDR_BYTES + CAP)
        return __LINE__;
    if (wasmos_ringbuf_is_pow2(0u))
        return __LINE__;
    if (wasmos_ringbuf_is_pow2(3u))
        return __LINE__;
    if (!wasmos_ringbuf_is_pow2(1u) || !wasmos_ringbuf_is_pow2(64u))
        return __LINE__;

    wasmos_ringbuf_t rb;
    if (wasmos_ringbuf_init(&rb, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (rb.capacity != CAP)
        return __LINE__;
    if (rb.data != g_region + WASMOS_RINGBUF_HDR_BYTES)
        return __LINE__;
    if (rb.hdr->magic != WASMOS_RINGBUF_MAGIC)
        return __LINE__;
    if (rb.hdr->version != WASMOS_RINGBUF_VERSION)
        return __LINE__;
    if (rb.hdr->hdr_bytes != WASMOS_RINGBUF_HDR_BYTES)
        return __LINE__;
    if (rb.hdr->capacity != CAP)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&rb))
        return __LINE__;
    if (wasmos_ringbuf_is_full(&rb))
        return __LINE__;
    if (wasmos_ringbuf_used(&rb) != 0u)
        return __LINE__;
    if (wasmos_ringbuf_free(&rb) != CAP)
        return __LINE__;

    /* The producer's and consumer's index words must not sit adjacent: the
     * header pads `read` well past `write` so the two owners store into
     * different words. */
    if ((uint8_t*)&rb.hdr->read - (uint8_t*)&rb.hdr->write < 16)
        return __LINE__;
    return 0;
}

static int test_reject_bad_params(void) {
    wasmos_ringbuf_t rb;
    /* non-power-of-two capacity. */
    if (wasmos_ringbuf_init(&rb, g_region, sizeof(g_region), 3u) == 0)
        return __LINE__;
    /* region too small for capacity. */
    if (wasmos_ringbuf_init(&rb, g_region, WASMOS_RINGBUF_HDR_BYTES + 4u, CAP) == 0)
        return __LINE__;
    /* attach must reject a region whose header is not a valid ring. */
    uint8_t junk[WASMOS_RINGBUF_HDR_BYTES + CAP];
    memset(junk, 0, sizeof(junk));
    if (wasmos_ringbuf_attach(&rb, junk, sizeof(junk)) == 0)
        return __LINE__;
    return 0;
}

static int test_attach_matches_init(void) {
    wasmos_ringbuf_t prod;
    if (wasmos_ringbuf_init(&prod, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    /* A second party attaches to the same region and sees the same geometry. */
    wasmos_ringbuf_t cons;
    if (wasmos_ringbuf_attach(&cons, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    if (cons.capacity != CAP)
        return __LINE__;
    if (cons.data != prod.data)
        return __LINE__;
    if (cons.hdr != prod.hdr)
        return __LINE__;
    return 0;
}

static int test_write_read_and_flow_control(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t src[100];
    for (int i = 0; i < 100; ++i)
        src[i] = (uint8_t)(i + 1);

    /* Ring holds CAP bytes; writing 100 must be truncated to CAP (flow control),
     * never overrun the consumer. */
    uint32_t n = wasmos_ringbuf_write(&p, src, 100u);
    if (n != CAP)
        return __LINE__;
    if (!wasmos_ringbuf_is_full(&c))
        return __LINE__;
    if (wasmos_ringbuf_free(&c) != 0u)
        return __LINE__;
    /* A write into a full ring writes nothing. */
    if (wasmos_ringbuf_write(&p, src, 1u) != 0u)
        return __LINE__;

    /* Consumer drains 20 bytes and they match. */
    uint8_t dst[100];
    memset(dst, 0, sizeof(dst));
    uint32_t got = wasmos_ringbuf_read(&c, dst, 20u);
    if (got != 20u)
        return __LINE__;
    if (memcmp(dst, src, 20u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != CAP - 20u)
        return __LINE__;

    /* Now 20 bytes are free again; the producer can add exactly 20. */
    if (wasmos_ringbuf_free(&p) != 20u)
        return __LINE__;
    n = wasmos_ringbuf_write(&p, src, 30u);
    if (n != 20u)
        return __LINE__;
    if (!wasmos_ringbuf_is_full(&p))
        return __LINE__;
    return 0;
}

static int test_wraparound_payload(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    /* Leave the queued span crossing the physical end of the data region: fill
     * the ring, drain all but the last 8 bytes, and the remaining bytes sit at
     * offsets CAP-8..CAP-1 while the next write starts again at offset 0. */
    uint8_t pad[CAP];
    for (uint32_t i = 0; i < CAP; ++i)
        pad[i] = (uint8_t)i;
    if (wasmos_ringbuf_write(&p, pad, CAP) != CAP)
        return __LINE__;
    uint8_t sink[CAP];
    if (wasmos_ringbuf_read(&c, sink, CAP - 8u) != CAP - 8u)
        return __LINE__;

    /* write index is at CAP (data offset 0), read at CAP-8: the 40 bytes land
     * at the start of the data region, behind the 8 still queued at its end. */
    uint8_t msg[40];
    for (int i = 0; i < 40; ++i)
        msg[i] = (uint8_t)(0x80 + i);
    if (wasmos_ringbuf_write(&p, msg, 40u) != 40u)
        return __LINE__;

    /* Drain everything in one read, which splits at the physical end, and
     * confirm order: the 8 leftover pad bytes, then the 40 msg bytes. */
    uint8_t out[64];
    memset(out, 0, sizeof(out));
    uint32_t total = wasmos_ringbuf_read(&c, out, sizeof(out));
    if (total != 48u)
        return __LINE__;
    for (uint32_t i = 0; i < 8u; ++i) {
        if (out[i] != (uint8_t)((CAP - 8u) + i))
            return __LINE__;
    }
    for (int i = 0; i < 40; ++i) {
        if (out[8 + i] != (uint8_t)(0x80 + i))
            return __LINE__;
    }
    return 0;
}

static int test_index_counter_wrap(void) {
    /* The free-running indices must behave correctly across the 2^32 wrap. Seed
     * write/read near UINT32_MAX and confirm occupancy math and a wrapping write
     * still work. */
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    p.hdr->write = 0xFFFFFFF0u;
    p.hdr->read = 0xFFFFFFF0u; /* empty at a near-max index */
    /* The shadows are loaded at attach, so both parties attach after the seed. */
    if (wasmos_ringbuf_attach(&p, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&p))
        return __LINE__;
    if (wasmos_ringbuf_free(&p) != CAP)
        return __LINE__;

    uint8_t src[32];
    for (int i = 0; i < 32; ++i)
        src[i] = (uint8_t)(i + 1);
    /* This write pushes the write counter across 0xFFFFFFFF. */
    if (wasmos_ringbuf_write(&p, src, 32u) != 32u)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 32u)
        return __LINE__; /* wrap-safe subtraction */

    uint8_t dst[32];
    memset(dst, 0, sizeof(dst));
    if (wasmos_ringbuf_read(&c, dst, 32u) != 32u)
        return __LINE__;
    if (memcmp(dst, src, 32u) != 0)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;
    return 0;
}

static int test_datagram_framing(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t a[10], b[5];
    for (int i = 0; i < 10; ++i)
        a[i] = (uint8_t)(0xA0 + i);
    for (int i = 0; i < 5; ++i)
        b[i] = (uint8_t)(0xB0 + i);

    /* Two records back to back occupy 4+10 then 4+5 = 23 bytes. */
    if (wasmos_ringbuf_write_record(&p, a, 10u) != 10)
        return __LINE__;
    if (wasmos_ringbuf_write_record(&p, b, 5u) != 5)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 23u)
        return __LINE__;

    /* Peek the first record's length without consuming. */
    uint32_t plen = 0;
    if (!wasmos_ringbuf_peek_record_len(&c, &plen) || plen != 10u)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 23u)
        return __LINE__; /* peek did not consume */

    uint8_t out[16];
    uint32_t rlen = 0;
    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 10)
        return __LINE__;
    if (rlen != 10u || memcmp(out, a, 10u) != 0)
        return __LINE__;

    /* Record boundaries are preserved: second read yields exactly b, not a
     * merged byte stream. */
    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 5)
        return __LINE__;
    if (rlen != 5u || memcmp(out, b, 5u) != 0)
        return __LINE__;

    /* Empty now: read_record reports it as such. */
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__;
    return 0;
}

static int test_datagram_undersized_dst_and_toobig(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t rec[20];
    for (int i = 0; i < 20; ++i)
        rec[i] = (uint8_t)(i + 1);
    if (wasmos_ringbuf_write_record(&p, rec, 20u) != 20)
        return __LINE__;

    /* Destination too small: TOO_LARGE, nothing consumed, length reported for
     * retry. */
    uint8_t small[8];
    uint32_t rlen = 0;
    if (wasmos_ringbuf_read_record(&c, small, sizeof(small), &rlen) !=
        WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE)
        return __LINE__;
    if (rlen != 20u)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 24u)
        return __LINE__; /* still queued */

    /* Retry with a big-enough buffer succeeds. */
    uint8_t big[20];
    memset(big, 0, sizeof(big));
    if (wasmos_ringbuf_read_record(&c, big, sizeof(big), &rlen) != 20)
        return __LINE__;
    if (memcmp(big, rec, 20u) != 0)
        return __LINE__;

    /* A record that cannot ever fit the capacity is rejected at write time. */
    uint8_t huge[CAP];
    if (wasmos_ringbuf_write_record(&p, huge, CAP) != WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE)
        return __LINE__;
    return 0;
}

static int test_doorbell_edge(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    g_notify_calls = 0;
    wasmos_ringbuf_set_notify(&p, count_notify, 0);

    uint8_t src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    /* First write into an empty ring fires the doorbell (empty->non-empty). */
    if (wasmos_ringbuf_write_signal(&p, src, 4u) != 4u)
        return __LINE__;
    if (g_notify_calls != 1)
        return __LINE__;
    /* Second write while non-empty must NOT fire (no edge). */
    if (wasmos_ringbuf_write_signal(&p, src, 4u) != 4u)
        return __LINE__;
    if (g_notify_calls != 1)
        return __LINE__;

    /* Drain fully, then the next write fires the edge again. */
    uint8_t dst[8];
    if (wasmos_ringbuf_read(&c, dst, 8u) != 8u)
        return __LINE__;
    if (wasmos_ringbuf_write_signal(&p, src, 2u) != 2u)
        return __LINE__;
    if (g_notify_calls != 2)
        return __LINE__;

    /* A signalled write that copies nothing (ring full) must not fire. */
    (void)wasmos_ringbuf_write(&p, src, CAP); /* fill */
    int before = g_notify_calls;
    if (wasmos_ringbuf_write_signal(&p, src, 1u) != 0u)
        return __LINE__;
    if (g_notify_calls != before)
        return __LINE__;

    /* Record-signal fires on the empty->non-empty edge too. */
    wasmos_ringbuf_t p2, c2;
    if (wasmos_ringbuf_init(&p2, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c2, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    g_notify_calls = 0;
    wasmos_ringbuf_set_notify(&p2, count_notify, 0);
    if (wasmos_ringbuf_write_record_signal(&p2, src, 4u) != 4)
        return __LINE__;
    if (g_notify_calls != 1)
        return __LINE__;
    if (wasmos_ringbuf_write_record_signal(&p2, src, 4u) != 4)
        return __LINE__;
    if (g_notify_calls != 1)
        return __LINE__; /* no edge */
    return 0;
}

static int test_flags(void) {
    wasmos_ringbuf_t rb;
    if (wasmos_ringbuf_init(&rb, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_flags(&rb) != 0u)
        return __LINE__;
    wasmos_ringbuf_set_flags(&rb, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    wasmos_ringbuf_set_flags(&rb, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
    uint32_t f = wasmos_ringbuf_flags(&rb);
    if ((f & WASMOS_RINGBUF_FLAG_PEER_CLOSED) == 0u)
        return __LINE__;
    if ((f & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED) == 0u)
        return __LINE__;
    if ((f & WASMOS_RINGBUF_FLAG_RESET) != 0u)
        return __LINE__;
    return 0;
}

static int test_zero_length_ops(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    g_notify_calls = 0;
    wasmos_ringbuf_set_notify(&p, count_notify, 0);

    uint8_t b[4] = {1, 2, 3, 4};
    /* Zero-length write is a no-op and never fires the doorbell. */
    if (wasmos_ringbuf_write(&p, b, 0u) != 0u)
        return __LINE__;
    if (wasmos_ringbuf_write_signal(&p, b, 0u) != 0u)
        return __LINE__;
    if (g_notify_calls != 0)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&p))
        return __LINE__;

    /* Reads/peeks/skips on an empty ring return 0, never underflow. */
    uint8_t o[4];
    if (wasmos_ringbuf_read(&c, o, 4u) != 0u)
        return __LINE__;
    if (wasmos_ringbuf_peek(&c, o, 4u) != 0u)
        return __LINE__;
    if (wasmos_ringbuf_skip(&c, 4u) != 0u)
        return __LINE__;
    if (wasmos_ringbuf_read(&c, o, 0u) != 0u)
        return __LINE__;
    return 0;
}

static int test_skip_and_short_read(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t src[30];
    for (int i = 0; i < 30; ++i)
        src[i] = (uint8_t)(i + 1);
    if (wasmos_ringbuf_write(&p, src, 30u) != 30u)
        return __LINE__;

    /* skip fewer than queued advances exactly that many. */
    if (wasmos_ringbuf_skip(&c, 10u) != 10u)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 20u)
        return __LINE__;
    /* skip more than remaining is clamped to what is queued. */
    if (wasmos_ringbuf_skip(&c, 100u) != 20u)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;
    /* short read on an empty ring returns 0. */
    uint8_t o[10];
    if (wasmos_ringbuf_read(&c, o, 10u) != 0u)
        return __LINE__;
    return 0;
}

static int test_record_size_boundary(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t big[CAP];
    for (uint32_t i = 0; i < CAP; ++i)
        big[i] = (uint8_t)i;

    /* The largest record that can ever fit has payload capacity-4 (its 4-byte
     * prefix uses the rest). It must succeed and fill the ring exactly. */
    if (wasmos_ringbuf_write_record(&p, big, CAP - 4u) != (int32_t)(CAP - 4u))
        return __LINE__;
    if (!wasmos_ringbuf_is_full(&p))
        return __LINE__;
    uint8_t sink[CAP];
    uint32_t rl = 0;
    if (wasmos_ringbuf_read_record(&c, sink, sizeof(sink), &rl) != (int32_t)(CAP - 4u))
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;

    /* One byte past the max never fits: rejected at write, nothing queued. */
    if (wasmos_ringbuf_write_record(&p, big, CAP - 3u) != WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE)
        return __LINE__;
    if (wasmos_ringbuf_write_record(&p, big, CAP) != WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&p))
        return __LINE__;
    return 0;
}

static int test_empty_datagram(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    /* A zero-length datagram is a real record: just its 4-byte prefix. */
    if (wasmos_ringbuf_write_record(&p, 0, 0u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 4u)
        return __LINE__;
    uint8_t o[4];
    uint32_t rl = 99u;
    if (wasmos_ringbuf_read_record(&c, o, sizeof(o), &rl) != 0)
        return __LINE__; /* 0 payload */
    if (rl != 0u)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;
    return 0;
}

static int test_record_wraparound(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    /* Push the indices to 60 so the next record crosses the physical end of the
     * 64-byte data region: its 4-byte prefix occupies 60..63 and the payload
     * resumes at offset 0. */
    uint8_t pad[CAP];
    for (uint32_t i = 0; i < CAP; ++i)
        pad[i] = (uint8_t)i;
    if (wasmos_ringbuf_write(&p, pad, 60u) != 60u)
        return __LINE__;
    uint8_t sink[CAP];
    if (wasmos_ringbuf_read(&c, sink, 60u) != 60u)
        return __LINE__;

    uint8_t rec[20];
    for (int i = 0; i < 20; ++i)
        rec[i] = (uint8_t)(0xC0 + i);
    if (wasmos_ringbuf_write_record(&p, rec, 20u) != 20)
        return __LINE__;

    uint8_t out[20];
    uint32_t rl = 0;
    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rl) != 20)
        return __LINE__;
    if (rl != 20u || memcmp(out, rec, 20u) != 0)
        return __LINE__;
    return 0;
}

/* Negative / mutual-distrust: a forged length prefix must not cause an
 * over-read or a bogus success — the consumer defends against a peer that
 * corrupts its own side of the shared ring. */
static int test_corrupt_record_prefix(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    /* Forge a prefix claiming a 1000-byte record (> capacity) via the byte API. */
    uint8_t bogus[4] = {0xE8, 0x03, 0x00, 0x00}; /* 1000 LE */
    if (wasmos_ringbuf_write(&p, bogus, 4u) != 4u)
        return __LINE__;
    uint8_t o[CAP];
    uint32_t rl = 12345u;
    if (wasmos_ringbuf_read_record(&c, o, sizeof(o), &rl) != WASMOS_ERR_LIBSYS_RING_CORRUPT)
        return __LINE__;
    if (rl != 12345u)
        return __LINE__; /* out_len untouched on corrupt */
    if (wasmos_ringbuf_used(&c) != 4u)
        return __LINE__; /* nothing consumed */

    /* Overflow case: len = 0xFFFFFFFF so len+4 wraps below 4. Must still reject
     * without over-reading. Reset the indices and forge the max prefix. */
    p.hdr->write = 0u;
    p.hdr->read = 0u;
    /* Both parties rebuild their handles, so the shadows follow the reset. */
    if (wasmos_ringbuf_attach(&p, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    uint8_t of[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    if (wasmos_ringbuf_write(&p, of, 4u) != 4u)
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, o, sizeof(o), &rl) != WASMOS_ERR_LIBSYS_RING_CORRUPT)
        return __LINE__;
    if (wasmos_ringbuf_used(&c) != 4u)
        return __LINE__;
    return 0;
}

static int test_partial_prefix_peek(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    /* Fewer than 4 bytes queued: no full length prefix yet. */
    uint8_t two[2] = {5, 0};
    if (wasmos_ringbuf_write(&p, two, 2u) != 2u)
        return __LINE__;
    uint32_t l = 999u;
    if (wasmos_ringbuf_peek_record_len(&c, &l) != 0)
        return __LINE__;
    if (l != 999u)
        return __LINE__; /* untouched */
    /* A correct producer publishes a record whole, so a partial prefix is a
     * truncated stream, not an empty ring. */
    uint8_t o[4];
    uint32_t rl = 0;
    if (wasmos_ringbuf_read_record(&c, o, sizeof(o), &rl) != WASMOS_ERR_LIBSYS_RING_CORRUPT)
        return __LINE__;
    return 0;
}

/* Full-state behavior: the core never blocks — a full ring makes writes copy
 * zero (backpressure), which is exactly the flow-control that stands in for
 * blocking. A producer that chooses to drop marks OVERFLOW_DROPPED, and the
 * consumer observes it. */
static int test_full_state_backpressure(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;

    uint8_t src[CAP];
    for (uint32_t i = 0; i < CAP; ++i)
        src[i] = (uint8_t)(i + 1);
    if (wasmos_ringbuf_write(&p, src, CAP) != CAP)
        return __LINE__;
    if (!wasmos_ringbuf_is_full(&p))
        return __LINE__;

    /* Repeated writes into a full ring copy nothing and never overrun. */
    for (int i = 0; i < 5; ++i) {
        if (wasmos_ringbuf_write(&p, src, CAP) != 0u)
            return __LINE__;
    }
    wasmos_ringbuf_set_flags(&p, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);

    /* Consumer frees exactly k; producer can then place exactly k, no more. */
    uint8_t dst[CAP];
    uint32_t k = 10u;
    if (wasmos_ringbuf_read(&c, dst, k) != k)
        return __LINE__;
    if (wasmos_ringbuf_free(&p) != k)
        return __LINE__;
    if (wasmos_ringbuf_write(&p, src, CAP) != k)
        return __LINE__;
    if (!wasmos_ringbuf_is_full(&p))
        return __LINE__;

    if ((wasmos_ringbuf_flags(&c) & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED) == 0u)
        return __LINE__;
    return 0;
}

/* --- concurrency: real producer/consumer threads over one shared region --- */

/* Small ring, large volume: forces continuous full/empty churn and wraparound
 * while two threads run the acquire/release protocol against each other. The
 * consumer verifies every byte arrives exactly once, in order. */
#define CC_BYTES (2u * 1000u * 1000u)
static uint8_t g_cc_region[WASMOS_RINGBUF_HDR_BYTES + CAP] __attribute__((aligned(64)));
/* Set by the consumer thread when a byte arrives out of sequence; the driver
 * reads it after joining both threads and reports any nonzero value as a
 * failure. Only the consumer writes it, so no ordering beyond the join is
 * needed. */
static volatile int g_cc_fail;

/* All four thread drivers below busy-retry with sched_yield: the core has no
 * blocking primitive, so a full ring (write copies 0) or an empty one (read
 * returns 0, read_record returns WASMOS_ERR_LIBSYS_RING_EMPTY) is simply retried until the peer
 * makes room or data. Each returns 0 unconditionally; failures are reported through the g_cc_*_fail
 * flags. */
static void* cc_byte_producer(void* arg) {
    wasmos_ringbuf_t* p = (wasmos_ringbuf_t*)arg;
    uint8_t stage[37]; /* odd sizes keep producer/consumer chunk boundaries misaligned */
    uint32_t seq = 0u;
    while (seq < CC_BYTES) {
        uint32_t chunk = 0u;
        while (chunk < sizeof(stage) && seq + chunk < CC_BYTES) {
            stage[chunk] = (uint8_t)((seq + chunk) & 0xFFu);
            chunk++;
        }
        uint32_t off = 0u;
        while (off < chunk) {
            uint32_t n = wasmos_ringbuf_write(p, stage + off, chunk - off);
            if (n == 0u) {
                sched_yield();
                continue;
            }
            off += n;
        }
        seq += chunk;
    }
    return 0;
}

static void* cc_byte_consumer(void* arg) {
    wasmos_ringbuf_t* c = (wasmos_ringbuf_t*)arg;
    uint8_t out[53];
    uint32_t rseq = 0u;
    while (rseq < CC_BYTES) {
        uint32_t n = wasmos_ringbuf_read(c, out, sizeof(out));
        if (n == 0u) {
            sched_yield();
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (out[i] != (uint8_t)((rseq + i) & 0xFFu)) {
                g_cc_fail = 1;
                return 0;
            }
        }
        rseq += n;
    }
    return 0;
}

static int test_concurrent_byte_stream(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_cc_region, sizeof(g_cc_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_cc_region, sizeof(g_cc_region)) != 0)
        return __LINE__;
    g_cc_fail = 0;
    pthread_t tp, tc;
    if (pthread_create(&tc, 0, cc_byte_consumer, &c) != 0)
        return __LINE__;
    if (pthread_create(&tp, 0, cc_byte_producer, &p) != 0)
        return __LINE__;
    pthread_join(tp, 0);
    pthread_join(tc, 0);
    if (g_cc_fail)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;
    return 0;
}

/* Concurrency over the record framing: each record carries its own index and a
 * checkable payload; the consumer verifies record boundaries, ordering, and
 * content are preserved under real threading and wraparound. */
#define CC_RECS 200000u
/* 256-byte capacity rather than CAP: a record here is up to 4+20 bytes, and the
 * ring must hold at least one whole record for the producer to make progress,
 * while staying small enough to keep it near-full throughout. */
static uint8_t g_cc_rec_region[WASMOS_RINGBUF_HDR_BYTES + 256u] __attribute__((aligned(64)));
/* Consumer-side failure code, read after the join: 1 = the read returned
 * anything other than the length the producer wrote for that record, 2 =
 * records arrived out of order (the index embedded in the payload does not
 * match), 3 = payload bytes differ. */
static volatile int g_cc_rec_fail;

static void* cc_rec_producer(void* arg) {
    wasmos_ringbuf_t* p = (wasmos_ringbuf_t*)arg;
    uint8_t buf[20];
    for (uint32_t idx = 0; idx < CC_RECS; ++idx) {
        uint32_t plen = 4u + (idx % 17u); /* 4..20 bytes */
        buf[0] = (uint8_t)(idx & 0xFFu);
        buf[1] = (uint8_t)((idx >> 8) & 0xFFu);
        buf[2] = (uint8_t)((idx >> 16) & 0xFFu);
        buf[3] = (uint8_t)((idx >> 24) & 0xFFu);
        for (uint32_t i = 4; i < plen; ++i)
            buf[i] = (uint8_t)((idx + i) & 0xFFu);
        while (wasmos_ringbuf_write_record(p, buf, plen) < 0)
            sched_yield();
    }
    return 0;
}

static void* cc_rec_consumer(void* arg) {
    wasmos_ringbuf_t* c = (wasmos_ringbuf_t*)arg;
    uint8_t buf[64];
    for (uint32_t idx = 0; idx < CC_RECS; ++idx) {
        uint32_t rlen = 0u;
        int32_t rc;
        while ((rc = wasmos_ringbuf_read_record(c, buf, sizeof(buf), &rlen)) ==
               WASMOS_ERR_LIBSYS_RING_EMPTY)
            sched_yield();
        uint32_t expect = 4u + (idx % 17u);
        if (rc < 0 || (uint32_t)rc != expect) {
            g_cc_rec_fail = 1;
            return 0;
        }
        uint32_t got = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                       ((uint32_t)buf[3] << 24);
        if (got != idx) {
            g_cc_rec_fail = 2;
            return 0;
        }
        for (uint32_t i = 4; i < expect; ++i) {
            if (buf[i] != (uint8_t)((idx + i) & 0xFFu)) {
                g_cc_rec_fail = 3;
                return 0;
            }
        }
    }
    return 0;
}

static int test_concurrent_records(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_cc_rec_region, sizeof(g_cc_rec_region), 256u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_cc_rec_region, sizeof(g_cc_rec_region)) != 0)
        return __LINE__;
    g_cc_rec_fail = 0;
    pthread_t tp, tc;
    if (pthread_create(&tc, 0, cc_rec_consumer, &c) != 0)
        return __LINE__;
    if (pthread_create(&tp, 0, cc_rec_producer, &p) != 0)
        return __LINE__;
    pthread_join(tp, 0);
    pthread_join(tc, 0);
    if (g_cc_rec_fail)
        return __LINE__;
    if (!wasmos_ringbuf_is_empty(&c))
        return __LINE__;
    return 0;
}

/* More negative attach cases: every header field the validator checks must
 * reject a mismatch, and init must reject a zero capacity. */
static int test_attach_negatives(void) {
    static uint8_t region[WASMOS_RINGBUF_HDR_BYTES + 64u] __attribute__((aligned(64)));
    wasmos_ringbuf_t rb, a;
    CK(wasmos_ringbuf_init(&rb, region, sizeof(region), 64u) == 0);
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) == 0); /* baseline good */

    rb.hdr->version = (uint16_t)(WASMOS_RINGBUF_VERSION + 1u);
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) != 0);
    rb.hdr->version = (uint16_t)WASMOS_RINGBUF_VERSION;

    rb.hdr->hdr_bytes = 32u;
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) != 0);
    rb.hdr->hdr_bytes = (uint16_t)WASMOS_RINGBUF_HDR_BYTES;

    rb.hdr->capacity = 3u; /* not a power of two */
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) != 0);
    rb.hdr->capacity = 64u;

    /* region smaller than the declared capacity needs. */
    CK(wasmos_ringbuf_attach(&a, region, WASMOS_RINGBUF_HDR_BYTES + 32u) != 0);

    rb.hdr->magic = 0xDEADBEEFu;
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) != 0);
    rb.hdr->magic = WASMOS_RINGBUF_MAGIC;
    CK(wasmos_ringbuf_attach(&a, region, sizeof(region)) == 0); /* restored */

    CK(wasmos_ringbuf_init(&rb, region, sizeof(region), 0u) != 0); /* zero cap */
    return 0;
}

#define PAGE 4096u

/* Transfer/record sizes referenced to the page. A deployed ring is page-backed
 * (overlaid on an xfer-buffer), so these are the sizes that matter in practice:
 * below a page, just shy of a page, exactly a page, the same three around two
 * pages, then a few larger multiples. Deliberately includes non-power-of-two
 * sizes (page-1, 2*page-1, 1.5 page) so the wrap split lands off any
 * alignment. */
static const uint32_t g_sizes[] = {
    PAGE / 2u,        /* below a page          (2048) */
    PAGE - 1u,        /* just shy of a page    (4095) */
    PAGE,             /* exactly a page        (4096) */
    PAGE + PAGE / 2u, /* below two pages       (6144) */
    2u * PAGE - 1u,   /* just shy of two pages (8191) */
    2u * PAGE,        /* exactly two pages     (8192) */
    4u * PAGE,        /* larger               (16384) */
    8u * PAGE,        /* larger               (32768) */
};
#define NSIZES (sizeof(g_sizes) / sizeof(g_sizes[0]))

static uint32_t next_pow2(uint32_t x) {
    uint32_t p = 1u;
    while (p < x)
        p <<= 1;
    return p;
}

/* Position-sensitive fill: the byte value depends on the index through a fine
 * term (i*3) and coarse terms (i>>8, i>>16), so ANY misplacement of the copy —
 * a wrong wrap-split size, or data landing at the wrong ring offset — changes
 * the bytes read back and fails the compare. The coarse terms defeat 256-byte
 * aliasing, so even a page-sized misplacement is caught, not just a small one.
 * This is what proves positions are correct, not merely that bytes arrived. */
static void fill_pattern(uint8_t* dst, uint32_t seed, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i)
        dst[i] = (uint8_t)(seed + i * 3u + (i >> 8) * 7u + (i >> 16) * 13u);
}

/* Offsets that make a `span`-byte transfer split at meaningful points in a ring
 * of `cap`: no wrap (0), ending exactly at the ring end (cap-span), wrap by one
 * byte (cap-span+1), a one-byte head (cap-1), and mid-ring (cap/2).
 * De-duplicated; returns the count (<= 5). */
static uint32_t wrap_offsets(uint32_t cap, uint32_t span, uint32_t* offs) {
    uint32_t cand[] = {0u, cap - span, cap - span + 1u, cap - 1u, cap / 2u};
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(cand) / sizeof(cand[0]); ++i) {
        if (cand[i] >= cap)
            continue;
        uint32_t dup = 0;
        for (uint32_t j = 0; j < n; ++j)
            if (offs[j] == cand[i])
                dup = 1;
        if (!dup)
            offs[n++] = cand[i];
    }
    return n;
}

/* Capacities to try for a transfer that needs `span` bytes: the smallest
 * power-of-two ring that holds it (transfer is a large fraction of the ring),
 * plus a big 16-page ring so the same transfer wraps deep inside a multi-page
 * ring — the realistic deployment case. Returns the count (1 or 2). */
static uint32_t caps_for_span(uint32_t span, uint32_t* caps) {
    uint32_t n = 0;
    caps[n++] = next_pow2(span);
    if (caps[0] != 16u * PAGE && span <= 16u * PAGE)
        caps[n++] = 16u * PAGE;
    return n;
}

/* Byte-stream size matrix: page-referenced transfer sizes x wrap-forcing
 * offsets x {tight ring, 16-page ring}. Write a position-sensitive pattern at
 * the chosen offset, read it back, verify byte-exact — proving the write/read
 * positions and the wraparound split are correct for real, page-scale sizes. */
static int test_wrap_size_matrix(void) {
    uint32_t maxsz = g_sizes[NSIZES - 1];
    uint8_t* src = (uint8_t*)malloc(maxsz);
    uint8_t* out = (uint8_t*)malloc(maxsz);
    if (src == 0 || out == 0)
        return __LINE__;
    for (uint32_t si = 0; si < NSIZES; ++si) {
        uint32_t size = g_sizes[si];
        uint32_t caps[2];
        uint32_t nc = caps_for_span(size, caps);
        for (uint32_t ci = 0; ci < nc; ++ci) {
            uint32_t cap = caps[ci];
            uint32_t total = wasmos_ringbuf_bytes_for(cap);
            uint8_t* region = (uint8_t*)malloc(total);
            if (region == 0)
                return __LINE__;
            uint32_t offs[5];
            uint32_t no = wrap_offsets(cap, size, offs);
            for (uint32_t oi = 0; oi < no; ++oi) {
                wasmos_ringbuf_t p, c;
                CK(wasmos_ringbuf_init(&p, region, total, cap) == 0);
                CK(wasmos_ringbuf_attach(&c, region, total) == 0);
                p.hdr->write = offs[oi];
                p.hdr->read = offs[oi];
                CK(wasmos_ringbuf_attach(&p, region, total) == 0); /* shadows follow the seed */
                CK(wasmos_ringbuf_attach(&c, region, total) == 0);
                fill_pattern(src, offs[oi], size);
                CK(wasmos_ringbuf_write(&p, src, size) == size);
                memset(out, 0, size);
                CK(wasmos_ringbuf_read(&c, out, size) == size);
                CK(memcmp(out, src, size) == 0); /* positions + wrap correct */
                CK(wasmos_ringbuf_is_empty(&c));
                g_cases++;
            }
            free(region);
        }
    }
    free(src);
    free(out);
    return 0;
}

/* Record size matrix: same page-referenced sizes for the datagram path. A
 * record (4-byte prefix + payload) is split wherever it crosses the wrap
 * boundary, and the offsets include ones where the prefix itself straddles it.
 * Verifies prefix + payload placement and the read-back content across the
 * wrap, both in a tight ring and wrapping inside a 16-page ring. */
static int test_record_size_matrix(void) {
    uint32_t maxsz = g_sizes[NSIZES - 1];
    uint8_t* src = (uint8_t*)malloc(maxsz);
    uint8_t* out = (uint8_t*)malloc(maxsz);
    if (src == 0 || out == 0)
        return __LINE__;
    for (uint32_t si = 0; si < NSIZES; ++si) {
        uint32_t plen = g_sizes[si];
        uint32_t need = plen + 4u; /* record occupies prefix + payload */
        uint32_t caps[2];
        uint32_t nc = caps_for_span(need, caps);
        for (uint32_t ci = 0; ci < nc; ++ci) {
            uint32_t cap = caps[ci];
            uint32_t total = wasmos_ringbuf_bytes_for(cap);
            uint8_t* region = (uint8_t*)malloc(total);
            if (region == 0)
                return __LINE__;
            uint32_t offs[5];
            uint32_t no = wrap_offsets(cap, need, offs);
            for (uint32_t oi = 0; oi < no; ++oi) {
                wasmos_ringbuf_t p, c;
                CK(wasmos_ringbuf_init(&p, region, total, cap) == 0);
                CK(wasmos_ringbuf_attach(&c, region, total) == 0);
                p.hdr->write = offs[oi]; /* prefix itself may straddle the wrap here */
                p.hdr->read = offs[oi];
                CK(wasmos_ringbuf_attach(&p, region, total) == 0); /* shadows follow the seed */
                CK(wasmos_ringbuf_attach(&c, region, total) == 0);
                fill_pattern(src, offs[oi] + 1u, plen);
                CK(wasmos_ringbuf_write_record(&p, src, plen) == (int32_t)plen);
                uint32_t rl = 0xFFFFFFFFu;
                memset(out, 0, plen);
                CK(wasmos_ringbuf_read_record(&c, out, maxsz, &rl) == (int32_t)plen);
                CK(rl == plen);
                CK(memcmp(out, src, plen) == 0); /* prefix+payload positions correct */
                CK(wasmos_ringbuf_is_empty(&c));
                g_cases++;
            }
            free(region);
        }
    }
    free(src);
    free(out);
    return 0;
}

/* xorshift32, deterministic (fixed seed) so the fuzz runs are reproducible. */
#define FZ_STEP(fz) ((fz) ^= (fz) << 13, (fz) ^= (fz) >> 17, (fz) ^= (fz) << 5, (fz))

/* Model-based byte-stream fuzz across several power-of-two capacities: random
 * write/read interleavings checked against a reference FIFO model. Where the
 * matrices prove size/offset placement, this proves the free-running index and
 * empty/full edges survive arbitrary interleaving. Each read is verified
 * byte-exact against the produced sequence, so positions are checked here too. */
static int test_fuzz_byte_stream(void) {
    static const uint32_t caps[] = {8u, 16u, 64u, 256u};
    for (uint32_t ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ++ci) {
        uint32_t cap = caps[ci];
        uint32_t total = wasmos_ringbuf_bytes_for(cap);
        uint8_t* region = (uint8_t*)malloc(total);
        if (region == 0)
            return __LINE__;
        wasmos_ringbuf_t p, c;
        CK(wasmos_ringbuf_init(&p, region, total, cap) == 0);
        CK(wasmos_ringbuf_attach(&c, region, total) == 0);
        uint32_t fz = 0x00C0FFEEu ^ cap;
        uint32_t produced = 0, consumed = 0;
        uint8_t buf[64], exp[64];
        for (int op = 0; op < 4000; ++op) {
            CK(wasmos_ringbuf_used(&p) == produced - consumed);
            uint32_t want = FZ_STEP(fz) % 41u; /* 0..40 */
            if (FZ_STEP(fz) & 1u) {
                for (uint32_t i = 0; i < want; ++i)
                    buf[i] = (uint8_t)((produced + i) & 0xFFu);
                uint32_t freeb = cap - (produced - consumed);
                uint32_t expect = want < freeb ? want : freeb;
                CK(wasmos_ringbuf_write(&p, buf, want) == expect);
                produced += expect;
            } else {
                uint32_t used = produced - consumed;
                uint32_t expect = want < used ? want : used;
                CK(wasmos_ringbuf_read(&c, buf, want) == expect);
                for (uint32_t i = 0; i < expect; ++i)
                    exp[i] = (uint8_t)((consumed + i) & 0xFFu);
                CK(memcmp(buf, exp, expect) == 0); /* one check per read */
                consumed += expect;
            }
        }
        free(region);
    }
    return 0;
}

/* Model-based record fuzz: random write_record / read_record against a FIFO
 * model of pending records (length + generating index). Every framing decision
 * (fit/no-fit, boundary, ordering, content) is checked against the model. */
static int test_fuzz_records(void) {
    const uint32_t cap = 256u;
    static uint8_t region[WASMOS_RINGBUF_HDR_BYTES + 256u] __attribute__((aligned(64)));
    wasmos_ringbuf_t p, c;
    CK(wasmos_ringbuf_init(&p, region, sizeof(region), cap) == 0);
    CK(wasmos_ringbuf_attach(&c, region, sizeof(region)) == 0);

    static uint32_t qlen[2048];
    static uint32_t qidx[2048];
    uint32_t head = 0, tail = 0, count = 0;
    uint32_t next_idx = 0;

    uint32_t fz = 0x9E3779B9u;
    uint8_t wbuf[44];
    uint8_t rbuf[300];
    for (int op = 0; op < 8000; ++op) {
        if (FZ_STEP(fz) & 1u) {
            uint32_t plen = FZ_STEP(fz) % 41u; /* 0..40 */
            for (uint32_t i = 0; i < plen; ++i)
                wbuf[i] = (uint8_t)((next_idx * 31u + i) & 0xFFu);
            uint32_t freeb = wasmos_ringbuf_free(&p);
            int32_t rc = wasmos_ringbuf_write_record(&p, wbuf, plen);
            if (plen + 4u <= freeb) {
                CK(rc == (int32_t)plen);
                qlen[tail] = plen;
                qidx[tail] = next_idx;
                tail = (tail + 1u) % 2048u;
                next_idx++;
                count++;
            } else {
                CK(rc == WASMOS_ERR_LIBSYS_RING_FULL); /* did not fit */
            }
        } else {
            uint32_t rlen = 0;
            int32_t rc = wasmos_ringbuf_read_record(&c, rbuf, sizeof(rbuf), &rlen);
            if (count == 0u) {
                CK(rc == WASMOS_ERR_LIBSYS_RING_EMPTY);
            } else {
                uint32_t elen = qlen[head];
                uint32_t eidx = qidx[head];
                CK(rc == (int32_t)elen);
                CK(rlen == elen);
                uint8_t exp[44];
                for (uint32_t i = 0; i < elen; ++i)
                    exp[i] = (uint8_t)((eidx * 31u + i) & 0xFFu);
                CK(memcmp(rbuf, exp, elen) == 0); /* one check per record */
                head = (head + 1u) % 2048u;
                count--;
            }
        }
    }
    return 0;
}

/* --- waiting for room (wasmos_ringbuf_arm_space / _space_waiter) --- */

/* One thread: a wait is armed only by the producer and answered once; the
 * arm's re-read reports the space freed before it. */
static int test_space_wait_contract(void) {
    wasmos_ringbuf_t rb;
    uint8_t fill[CAP];
    memset(fill, 0, sizeof(fill));
    memset(g_region, 0xA5, sizeof(g_region)); /* init clears the wait words too */
    if (wasmos_ringbuf_init(&rb, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_space_waiter(&rb) != 0)
        return __LINE__; /* nothing armed */
    if (wasmos_ringbuf_write(&rb, fill, CAP) != CAP)
        return __LINE__;
    if (wasmos_ringbuf_arm_space(&rb) != 0u)
        return __LINE__; /* full: the wait is armed */
    if (wasmos_ringbuf_arm_space(&rb) != 0u)
        return __LINE__; /* armed twice: still one wait */
    if (wasmos_ringbuf_skip(&rb, 10u) != 10u)
        return __LINE__;
    if (wasmos_ringbuf_space_waiter(&rb) != 1)
        return __LINE__;
    if (wasmos_ringbuf_space_waiter(&rb) != 0)
        return __LINE__; /* answered */
    if (wasmos_ringbuf_arm_space(&rb) != 10u)
        return __LINE__; /* room freed before the arm is seen */
    if (wasmos_ringbuf_space_waiter(&rb) != 1)
        return __LINE__; /* and the arm still stands */
    return 0;
}

/* Two threads, the producer parking for real: whenever the ring is full it
 * arms a wait and, when the re-read still finds no room, sleeps until the
 * consumer posts a wakeup, which the consumer does only for an armed wait it
 * finds after a read. A lost wakeup leaves the producer asleep, and the timed
 * sleep fails the case. */
#define SW_BYTES (1000u * 1000u)
static uint8_t g_sw_region[WASMOS_RINGBUF_HDR_BYTES + CAP] __attribute__((aligned(64)));
static pthread_mutex_t g_sw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sw_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_sw_posted; /* wakeups posted, under g_sw_lock */
static volatile int g_sw_fail;

static void* sw_producer(void* arg) {
    wasmos_ringbuf_t* p = (wasmos_ringbuf_t*)arg;
    uint8_t stage[29];
    uint32_t seq = 0u;
    uint32_t taken = 0u;
    while (seq < SW_BYTES && !g_sw_fail) {
        uint32_t chunk = 0u;
        while (chunk < sizeof(stage) && seq + chunk < SW_BYTES) {
            stage[chunk] = (uint8_t)((seq + chunk) & 0xFFu);
            chunk++;
        }
        uint32_t off = 0u;
        while (off < chunk && !g_sw_fail) {
            uint32_t n = wasmos_ringbuf_write(p, stage + off, chunk - off);
            if (n != 0u) {
                off += n;
                continue;
            }
            if (wasmos_ringbuf_arm_space(p) != 0u) {
                continue;
            }
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 10;
            pthread_mutex_lock(&g_sw_lock);
            while (g_sw_posted == taken && !g_sw_fail) {
                if (pthread_cond_timedwait(&g_sw_cond, &g_sw_lock, &deadline) != 0) {
                    g_sw_fail = 2; /* the wakeup never came */
                    break;
                }
            }
            taken = g_sw_posted;
            pthread_mutex_unlock(&g_sw_lock);
        }
        seq += chunk;
    }
    return 0;
}

static void* sw_consumer(void* arg) {
    wasmos_ringbuf_t* c = (wasmos_ringbuf_t*)arg;
    uint8_t out[41];
    uint32_t rseq = 0u;
    while (rseq < SW_BYTES && !g_sw_fail) {
        uint32_t n = wasmos_ringbuf_read(c, out, sizeof(out));
        if (n == 0u) {
            sched_yield();
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (out[i] != (uint8_t)((rseq + i) & 0xFFu)) {
                g_sw_fail = 1;
                return 0;
            }
        }
        rseq += n;
        if (wasmos_ringbuf_space_waiter(c)) {
            pthread_mutex_lock(&g_sw_lock);
            ++g_sw_posted;
            pthread_cond_signal(&g_sw_cond);
            pthread_mutex_unlock(&g_sw_lock);
        }
    }
    return 0;
}

static int test_concurrent_space_wait(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_sw_region, sizeof(g_sw_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_sw_region, sizeof(g_sw_region)) != 0)
        return __LINE__;
    g_sw_fail = 0;
    g_sw_posted = 0u;
    pthread_t tp, tc;
    if (pthread_create(&tc, 0, sw_consumer, &c) != 0)
        return __LINE__;
    if (pthread_create(&tp, 0, sw_producer, &p) != 0)
        return __LINE__;
    pthread_join(tp, 0);
    pthread_join(tc, 0);
    if (g_sw_fail)
        return __LINE__;
    return 0;
}

/* wasmos_ringbuf_publish_wake / _park_ready, one party at a time: a batch
 * onto a ring the consumer has read to the end wakes it, a batch behind
 * records it has not read yet does not, and the consumer's pre-park check
 * tells a ring that filled meanwhile from an empty one. */
static int test_publish_wake_edges(void) {
    wasmos_ringbuf_t p, c;
    uint8_t rec[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t out[8];
    uint32_t len = 0u;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    uint32_t since = p.my_write;
    if (wasmos_ringbuf_publish_wake(&p, since) != 0)
        return __LINE__; /* nothing new: no wake */
    if (wasmos_ringbuf_write_record_deferred(&p, rec, sizeof(rec)) != (int32_t)sizeof(rec))
        return __LINE__;
    if (wasmos_ringbuf_park_ready(&c) != 1)
        return __LINE__; /* deferred: not published yet */
    if (wasmos_ringbuf_publish_wake(&p, since) != 1)
        return __LINE__; /* the consumer read everything: wake it */
    since = p.my_write;
    if (wasmos_ringbuf_write_record_deferred(&p, rec, sizeof(rec)) != (int32_t)sizeof(rec))
        return __LINE__;
    if (wasmos_ringbuf_publish_wake(&p, since) != 0)
        return __LINE__; /* the first batch is unread: the consumer is awake */
    if (wasmos_ringbuf_park_ready(&c) != 0)
        return __LINE__; /* records to read: do not park */
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &len) != (int32_t)sizeof(rec))
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &len) != (int32_t)sizeof(rec))
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &len) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__;
    if (wasmos_ringbuf_park_ready(&c) != 1)
        return __LINE__;
    since = p.my_write;
    if (wasmos_ringbuf_write_record_deferred(&p, rec, sizeof(rec)) != (int32_t)sizeof(rec))
        return __LINE__;
    if (wasmos_ringbuf_publish_wake(&p, since) != 1)
        return __LINE__; /* drained and parked: wake it */
    /* A consumer index no correct consumer can hold reads as "wake". Every
     * write refuses a ring whose `read` is corrupt, so the shadow is moved
     * directly, as a write of one zero-length record would. */
    __atomic_store_n(&c.hdr->read, since + 3u * CAP, __ATOMIC_RELAXED);
    since = p.my_write;
    p.my_write += 4u;
    if (wasmos_ringbuf_publish_wake(&p, since) != 1)
        return __LINE__;
    return 0;
}

/* Two threads, the consumer parking for real: it drains the ring, asks
 * wasmos_ringbuf_park_ready, and sleeps on a doorbell only when that finds the
 * ring still empty. The producer publishes batches of records of varying size
 * with wasmos_ringbuf_publish_wake and rings the doorbell only when it says
 * so. A lost wakeup leaves the consumer asleep with records in the ring, and
 * the timed sleep fails the case; every record must arrive, in order, with
 * fewer doorbells than batches. */
#define PW_RECORDS 200000u
static uint8_t g_pw_region[WASMOS_RINGBUF_HDR_BYTES + CAP] __attribute__((aligned(64)));
static pthread_mutex_t g_pw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pw_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_pw_raised; /* the doorbell, under g_pw_lock: rings not yet taken */
static uint32_t g_pw_rings;  /* rings in total */
static uint32_t g_pw_batches;
static volatile int g_pw_fail;

static void* pw_producer(void* arg) {
    wasmos_ringbuf_t* p = (wasmos_ringbuf_t*)arg;
    uint8_t rec[13];
    uint32_t seq = 0u;
    while (seq < PW_RECORDS && !g_pw_fail) {
        uint32_t since = p->my_write;
        uint32_t batch = 1u + (seq % 5u);
        uint32_t queued = 0u;
        while (queued < batch && seq < PW_RECORDS) {
            uint32_t n = 1u + (seq % sizeof(rec));
            for (uint32_t i = 0; i < n; ++i)
                rec[i] = (uint8_t)(seq + i);
            int32_t rc = wasmos_ringbuf_write_record_deferred(p, rec, n);
            if (rc == WASMOS_ERR_LIBSYS_RING_FULL)
                break;
            if (rc != (int32_t)n) {
                g_pw_fail = 1;
                return 0;
            }
            seq++;
            queued++;
        }
        if (queued == 0u) {
            sched_yield(); /* full: the consumer is awake and draining */
            continue;
        }
        g_pw_batches++;
        if (wasmos_ringbuf_publish_wake(p, since)) {
            pthread_mutex_lock(&g_pw_lock);
            g_pw_raised++;
            g_pw_rings++;
            pthread_cond_signal(&g_pw_cond);
            pthread_mutex_unlock(&g_pw_lock);
        }
    }
    return 0;
}

static void* pw_consumer(void* arg) {
    wasmos_ringbuf_t* c = (wasmos_ringbuf_t*)arg;
    uint8_t out[16];
    uint32_t seq = 0u;
    while (seq < PW_RECORDS && !g_pw_fail) {
        /* Take the doorbell before draining, so a ring during the drain stays
         * raised for the wait below. */
        pthread_mutex_lock(&g_pw_lock);
        g_pw_raised = 0u;
        pthread_mutex_unlock(&g_pw_lock);
        for (;;) {
            uint32_t len = 0u;
            int32_t rc = wasmos_ringbuf_read_record(c, out, sizeof(out), &len);
            if (rc == WASMOS_ERR_LIBSYS_RING_EMPTY)
                break;
            uint32_t n = 1u + (seq % 13u);
            if (rc != (int32_t)n) {
                g_pw_fail = 1;
                return 0;
            }
            for (uint32_t i = 0; i < n; ++i) {
                if (out[i] != (uint8_t)(seq + i)) {
                    g_pw_fail = 1;
                    return 0;
                }
            }
            seq++;
        }
        if (seq >= PW_RECORDS || !wasmos_ringbuf_park_ready(c))
            continue;
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 10;
        pthread_mutex_lock(&g_pw_lock);
        while (g_pw_raised == 0u && !g_pw_fail) {
            if (pthread_cond_timedwait(&g_pw_cond, &g_pw_lock, &deadline) != 0) {
                g_pw_fail = 2; /* the wakeup never came */
                break;
            }
        }
        pthread_mutex_unlock(&g_pw_lock);
    }
    return 0;
}

static int test_concurrent_publish_wake(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_pw_region, sizeof(g_pw_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_pw_region, sizeof(g_pw_region)) != 0)
        return __LINE__;
    g_pw_fail = 0;
    g_pw_raised = 0u;
    g_pw_rings = 0u;
    g_pw_batches = 0u;
    pthread_t tp, tc;
    if (pthread_create(&tc, 0, pw_consumer, &c) != 0)
        return __LINE__;
    if (pthread_create(&tp, 0, pw_producer, &p) != 0)
        return __LINE__;
    pthread_join(tp, 0);
    pthread_join(tc, 0);
    if (g_pw_fail)
        return __LINE__;
    if (g_pw_rings == 0u || g_pw_rings > g_pw_batches)
        return __LINE__;
    return 0;
}

/* --- a peer that writes the other party's index (#1083) ---
 *
 * Each case plays the hostile peer by storing straight into the shared header,
 * which a peer that shares the region can always do. */

/* Regression: #1083 -- the consumer took `write - read` from the peer's
 * `write` unchecked, so a producer that pushed `write` more than a capacity
 * ahead made `used` report more bytes than the ring can hold and made
 * read_record hand out a record from a span no producer could have published. */
static int test_peer_write_past_capacity(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    const uint8_t rec[4] = {'A', 'B', 'C', 'D'};
    if (wasmos_ringbuf_write_record(&p, rec, sizeof(rec)) != (int32_t)sizeof(rec))
        return __LINE__;

    /* The peer moves `write` one byte past a full ring. */
    __atomic_store_n(&p.hdr->write, p.hdr->read + CAP + 1u, __ATOMIC_RELEASE);

    if (wasmos_ringbuf_used(&c) > CAP)
        return __LINE__; /* more queued than the ring holds */
    uint8_t out[16];
    uint32_t rlen = 0;
    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) >= 0)
        return __LINE__; /* a record read out of a corrupt span */
    return 0;
}

/* Regression: #1083 -- a peer `write` moved back below the consumer's read
 * position made `write - read` wrap to a huge span, so read_record parsed the
 * stale bytes of an earlier lap as a fresh record and returned them. */
static int test_peer_write_rewound(void) {
    enum { SMALL = 16u };
    static uint8_t region[WASMOS_RINGBUF_HDR_BYTES + SMALL] __attribute__((aligned(64)));
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, region, sizeof(region), SMALL) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, region, sizeof(region)) != 0)
        return __LINE__;
    /* Three 8-byte records through a 16-byte ring: the third overwrites the
     * first, so offset 8 still holds the second -- stale, already consumed. */
    const uint8_t recs[3][4] = {{'a', 'a', 'a', 'a'}, {'b', 'b', 'b', 'b'}, {'c', 'c', 'c', 'c'}};
    uint8_t out[8];
    uint32_t rlen = 0;
    for (int i = 0; i < 3; ++i) {
        if (wasmos_ringbuf_write_record(&p, recs[i], 4u) != 4)
            return __LINE__;
        if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 4)
            return __LINE__;
    }
    /* Consumer at 24; the peer rewinds `write` below it. */
    __atomic_store_n(&p.hdr->write, 20u, __ATOMIC_RELEASE);

    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) >= 0)
        return __LINE__; /* a record read behind the consumer's position */
    for (uint32_t i = 0; i < sizeof(out); ++i) {
        if (out[i] != 0u)
            return __LINE__; /* stale bytes copied out */
    }
    return 0;
}

/* Regression: #1083 -- read_record answered both "nothing queued" and "the
 * length prefix is corrupt" with the same value, so a consumer could not tell
 * an idle peer from a broken one and kept polling a ring that never recovers. */
static int test_empty_and_corrupt_differ(void) {
    wasmos_ringbuf_t p, c;
    uint8_t out[CAP];
    uint32_t rlen = 0;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    int32_t empty = wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen);

    /* A length prefix no producer could publish: 0xFFFFFFF0 bytes. */
    const uint8_t bogus[4] = {0xF0, 0xFF, 0xFF, 0xFF};
    if (wasmos_ringbuf_write(&p, bogus, sizeof(bogus)) != sizeof(bogus))
        return __LINE__;
    int32_t corrupt = wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen);

    if (empty >= 0 || corrupt >= 0)
        return __LINE__; /* neither is a record */
    if (empty == corrupt)
        return __LINE__; /* indistinguishable */
    return 0;
}

/* Regression: #1083 -- the consumer re-read its own `read` index from shared
 * memory on every call, so a peer that stored the old value back made it
 * deliver a record it had already consumed a second time. */
static int test_no_replay_after_read_rewind(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    const uint8_t rec[6] = {'r', 'e', 'p', 'l', 'a', 'y'};
    if (wasmos_ringbuf_write_record(&p, rec, sizeof(rec)) != (int32_t)sizeof(rec))
        return __LINE__;
    uint8_t out[16];
    uint32_t rlen = 0;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != (int32_t)sizeof(rec))
        return __LINE__;

    /* The peer stores the consumer's `read` back to where it was. */
    __atomic_store_n(&p.hdr->read, 0u, __ATOMIC_RELEASE);

    memset(out, 0, sizeof(out));
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) >= 0)
        return __LINE__; /* the consumed record delivered again */
    return 0;
}

/* Regression: #1083 -- the byte-stream calls copied min(len, span) with the
 * span taken from a peer-written index, so a peer index more than a capacity
 * away let read, peek and write copy `len` bytes, running past the end of the
 * data region; the wrap split assumes a count no larger than the capacity. */
static int test_byte_stream_stays_in_region(void) {
    enum { GUARD = 64u, GUARD_BYTE = 0xEEu, LEN = 3u * CAP };
    static uint8_t region[WASMOS_RINGBUF_HDR_BYTES + CAP + GUARD] __attribute__((aligned(64)));
    uint8_t buf[LEN];
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, region, WASMOS_RINGBUF_HDR_BYTES + CAP, CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, region, WASMOS_RINGBUF_HDR_BYTES + CAP) != 0)
        return __LINE__;
    uint8_t* guard = region + WASMOS_RINGBUF_HDR_BYTES + CAP;
    memset(guard, GUARD_BYTE, GUARD);

    /* Producer: the peer moves `read` half the index space away. */
    __atomic_store_n(&p.hdr->read, 0x80000000u, __ATOMIC_RELEASE);
    memset(buf, 0x11, sizeof(buf));
    if (wasmos_ringbuf_write(&p, buf, LEN) > CAP)
        return __LINE__; /* wrote more than the ring holds */
    for (uint32_t i = 0; i < GUARD; ++i) {
        if (guard[i] != GUARD_BYTE)
            return __LINE__; /* stored past the data region */
    }

    /* Consumer: the peer moves `write` half the index space away. */
    __atomic_store_n(&p.hdr->read, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&p.hdr->write, 0x80000000u, __ATOMIC_RELEASE);
    if (wasmos_ringbuf_peek(&c, buf, LEN) > CAP)
        return __LINE__; /* peeked past the data region */
    if (wasmos_ringbuf_read(&c, buf, LEN) > CAP)
        return __LINE__; /* read past the data region */
    if (wasmos_ringbuf_skip(&c, LEN) > CAP)
        return __LINE__; /* skipped more than the ring holds */
    return 0;
}

/* --- index primitives (docs/architecture/33-completion-ports.md) --- */

/* avail and space count whole units of the caller's item size, from the
 * caller's side, and a unit of 0 is refused. */
static int test_avail_space_in_units(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    if (wasmos_ringbuf_avail(&c, 1u) != 0 || wasmos_ringbuf_space(&p, 1u) != (int32_t)CAP)
        return __LINE__;
    uint8_t src[20];
    memset(src, 7, sizeof(src));
    if (wasmos_ringbuf_write(&p, src, sizeof(src)) != sizeof(src))
        return __LINE__;
    if (wasmos_ringbuf_avail(&c, 1u) != 20)
        return __LINE__;
    if (wasmos_ringbuf_avail(&c, 8u) != 2)
        return __LINE__; /* two whole 8-byte items, the rest is a partial one */
    if (wasmos_ringbuf_space(&p, 1u) != (int32_t)(CAP - 20u))
        return __LINE__;
    if (wasmos_ringbuf_space(&p, 16u) != (int32_t)((CAP - 20u) / 16u))
        return __LINE__;
    if (wasmos_ringbuf_avail(&c, 0u) != WASMOS_ERR_LIBSYS_BAD_ARGS ||
        wasmos_ringbuf_space(&p, 0u) != WASMOS_ERR_LIBSYS_BAD_ARGS)
        return __LINE__;
    /* A peer index outside the capacity is corruption, not a count. */
    __atomic_store_n(&p.hdr->write, c.my_read + CAP + 1u, __ATOMIC_RELEASE);
    if (wasmos_ringbuf_avail(&c, 1u) != WASMOS_ERR_LIBSYS_RING_CORRUPT)
        return __LINE__;
    __atomic_store_n(&p.hdr->read, p.my_write + 1u, __ATOMIC_RELEASE);
    if (wasmos_ringbuf_space(&p, 1u) != WASMOS_ERR_LIBSYS_RING_CORRUPT)
        return __LINE__;
    return 0;
}

/* A slot-indexed ring: the producer fills slots and advances its shadow with
 * produce; the consumer sees nothing until publish, then everything at once,
 * and the producer gets the slots back only at publish_read. */
static int test_produce_publish_consume(void) {
    enum { SLOTS = 8u, SLOT_BYTES = 8u };
    static uint8_t region[WASMOS_RINGBUF_HDR_BYTES + SLOTS * SLOT_BYTES]
        __attribute__((aligned(64)));
    wasmos_ringbuf_t p, c;
    /* capacity counts slots; the region holds SLOTS * SLOT_BYTES bytes of them. */
    if (wasmos_ringbuf_init(&p, region, sizeof(region), SLOTS) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, region, sizeof(region)) != 0)
        return __LINE__;
    for (uint32_t i = 0; i < 3u; ++i) {
        memset(p.data + ((p.my_write & (SLOTS - 1u)) * SLOT_BYTES), (int)(0x40 + i), SLOT_BYTES);
        if (wasmos_ringbuf_produce(&p, 1u) != 0)
            return __LINE__;
    }
    if (wasmos_ringbuf_avail(&c, 1u) != 0)
        return __LINE__; /* produced, not published: invisible */
    if (wasmos_ringbuf_space(&p, 1u) != (int32_t)(SLOTS - 3u))
        return __LINE__; /* the producer counts its own unpublished slots */
    wasmos_ringbuf_publish(&p);
    if (wasmos_ringbuf_avail(&c, 1u) != 3)
        return __LINE__;
    for (uint32_t i = 0; i < 3u; ++i) {
        if (c.data[(c.my_read & (SLOTS - 1u)) * SLOT_BYTES] != (uint8_t)(0x40 + i))
            return __LINE__;
        if (wasmos_ringbuf_consume(&c, 1u) != 0)
            return __LINE__;
    }
    if (wasmos_ringbuf_space(&p, 1u) != (int32_t)(SLOTS - 3u))
        return __LINE__; /* consumed, not published: still held */
    wasmos_ringbuf_publish_read(&c);
    if (wasmos_ringbuf_space(&p, 1u) != (int32_t)SLOTS)
        return __LINE__;
    /* More than the room, or than what is published, advances nothing. */
    if (wasmos_ringbuf_produce(&p, SLOTS + 1u) != WASMOS_ERR_LIBSYS_BAD_ARGS)
        return __LINE__;
    if (wasmos_ringbuf_consume(&c, 1u) != WASMOS_ERR_LIBSYS_BAD_ARGS)
        return __LINE__;
    if (p.my_write != 3u || c.my_read != 3u)
        return __LINE__;
    return 0;
}

/* Deferred records are stored whole but invisible until one publish, which
 * makes all of them visible together; a failed deferred store changes nothing. */
static int test_write_record_deferred(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    const uint8_t a[3] = {1, 2, 3};
    const uint8_t b[5] = {4, 5, 6, 7, 8};
    if (wasmos_ringbuf_write_record_deferred(&p, a, sizeof(a)) != 3)
        return __LINE__;
    if (wasmos_ringbuf_write_record_deferred(&p, b, sizeof(b)) != 5)
        return __LINE__;
    uint8_t out[16];
    uint32_t rlen = 0;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__; /* stored, not published */
    /* Room is the producer's: 7 + 9 bytes are spoken for. */
    uint8_t big[CAP];
    memset(big, 0, sizeof(big));
    if (wasmos_ringbuf_write_record_deferred(&p, big, CAP - 16u - 3u) !=
        WASMOS_ERR_LIBSYS_RING_FULL)
        return __LINE__;
    wasmos_ringbuf_publish(&p);
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 3 || memcmp(out, a, 3u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 5 || memcmp(out, b, 5u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__;
    return 0;
}

/* A zero-length record is a record: read_record returns 0 for it, which is
 * neither EMPTY nor any other code, and consumes its prefix. */
static int test_zero_length_record_is_not_empty(void) {
    wasmos_ringbuf_t p, c;
    if (wasmos_ringbuf_init(&p, g_region, sizeof(g_region), CAP) != 0)
        return __LINE__;
    if (wasmos_ringbuf_attach(&c, g_region, sizeof(g_region)) != 0)
        return __LINE__;
    uint8_t out[4];
    uint32_t rlen = 99u;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__;
    if (rlen != 99u)
        return __LINE__; /* untouched on EMPTY */
    if (wasmos_ringbuf_write_record(&p, 0, 0u) != 0)
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != 0 || rlen != 0u)
        return __LINE__;
    if (wasmos_ringbuf_read_record(&c, out, sizeof(out), &rlen) != WASMOS_ERR_LIBSYS_RING_EMPTY)
        return __LINE__; /* the record was consumed */
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_bytes_for_and_layout),
        WASMOS_TEST_CASE(test_reject_bad_params),
        WASMOS_TEST_CASE(test_attach_matches_init),
        WASMOS_TEST_CASE(test_write_read_and_flow_control),
        WASMOS_TEST_CASE(test_wraparound_payload),
        WASMOS_TEST_CASE(test_index_counter_wrap),
        WASMOS_TEST_CASE(test_datagram_framing),
        WASMOS_TEST_CASE(test_datagram_undersized_dst_and_toobig),
        WASMOS_TEST_CASE(test_doorbell_edge),
        WASMOS_TEST_CASE(test_flags),
        WASMOS_TEST_CASE(test_zero_length_ops),
        WASMOS_TEST_CASE(test_skip_and_short_read),
        WASMOS_TEST_CASE(test_record_size_boundary),
        WASMOS_TEST_CASE(test_empty_datagram),
        WASMOS_TEST_CASE(test_record_wraparound),
        WASMOS_TEST_CASE(test_corrupt_record_prefix),
        WASMOS_TEST_CASE(test_partial_prefix_peek),
        WASMOS_TEST_CASE(test_full_state_backpressure),
        WASMOS_TEST_CASE(test_attach_negatives),
        WASMOS_TEST_CASE(test_wrap_size_matrix),
        WASMOS_TEST_CASE(test_record_size_matrix),
        WASMOS_TEST_CASE(test_fuzz_byte_stream),
        WASMOS_TEST_CASE(test_fuzz_records),
        WASMOS_TEST_CASE(test_concurrent_byte_stream),
        WASMOS_TEST_CASE(test_concurrent_records),
        WASMOS_TEST_CASE(test_space_wait_contract),
        WASMOS_TEST_CASE(test_concurrent_space_wait),
        WASMOS_TEST_CASE(test_publish_wake_edges),
        WASMOS_TEST_CASE(test_concurrent_publish_wake),
        WASMOS_TEST_CASE(test_peer_write_past_capacity),
        WASMOS_TEST_CASE(test_peer_write_rewound),
        WASMOS_TEST_CASE(test_empty_and_corrupt_differ),
        WASMOS_TEST_CASE(test_no_replay_after_read_rewind),
        WASMOS_TEST_CASE(test_byte_stream_stays_in_region),
        WASMOS_TEST_CASE(test_avail_space_in_units),
        WASMOS_TEST_CASE(test_produce_publish_consume),
        WASMOS_TEST_CASE(test_write_record_deferred),
        WASMOS_TEST_CASE(test_zero_length_record_is_not_empty),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    if (wasmos_test_run_all(cases, groups) != 0) {
        return 1;
    }
    printf(
        "test_ringbuf: %d groups, %ld size cases, %ld checks passed\n", groups, g_cases, g_checks);
    return 0;
}
