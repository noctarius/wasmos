#ifndef WASMOS_RINGBUF_H
#define WASMOS_RINGBUF_H

/* General-purpose single-producer/single-consumer byte ring buffer.
 *
 * Pure ring logic over a caller-provided memory region and a notify callback,
 * with NO IPC, buffer-object, or transport knowledge — the same shape as the
 * vring core (wasmos/vring.h). The region is expected to live in memory shared
 * by exactly two parties (one producer, one consumer): typically an xfer-buffer
 * object one side owns and borrows to the other, overlaid at a stable address
 * on both ends. This core does not create, map, or borrow that region; it only
 * reads and writes the header + data bytes inside it.
 *
 * Layout (matches docs/architecture/22, but not networking-specific):
 *   +0            64-byte header (wasmos_ringbuf_hdr_t)
 *   +64           data region: `capacity` bytes, capacity a power of two
 *
 * Indices are free-running unsigned 32-bit counters, never stored modulo:
 *   empty = (write == read);  full = (write - read == capacity)
 * Index into the data region with `pos & (capacity - 1)`. Unsigned wrap at 2^32
 * is harmless with a power-of-two capacity, and this removes the read==write
 * full/empty ambiguity a modulo scheme has.
 *
 * Ordering is directional acquire/release, not a global barrier. The producer
 * writes payload then release-stores `write`; the consumer acquire-loads `write`
 * before reading payload, then release-stores `read`. Symmetric on the other
 * index. On x86 aligned u32 accesses are atomic and TSO supplies most ordering,
 * but the discipline (do the ops in that order, with acquire/release) is what
 * makes it correct, not the atomicity alone.
 *
 * Framing: the ring is byte-oriented. A raw byte stream (e.g. TCP) uses
 * wasmos_ringbuf_write / _read directly. A datagram stream (e.g. UDP) prefixes
 * each record with a 4-byte length using wasmos_ringbuf_write_record /
 * _read_record; a record is written all-or-nothing so a visible length prefix
 * always has its full payload behind it.
 *
 * Mutual distrust: the peer can write every byte of the region, its own index,
 * our index and the header included. The core therefore guarantees, against
 * any peer:
 *   - Shadow indices. Each handle keeps a private copy of the index its party
 *     owns (`my_read` for the consumer, `my_write` for the producer), loaded
 *     once at init/attach and never read back from shared memory; the shared
 *     word is only ever stored, to publish the shadow. A peer that rewinds our
 *     index therefore cannot make us replay records or overwrite unread bytes.
 *   - Validated peer indices. Each call loads the peer's index once and checks
 *     the span it implies against the capacity cached at attach (never
 *     re-read): consumer `0 <= peer_write - my_read <= capacity`, producer
 *     `0 <= my_write - peer_read <= capacity`. A span outside that range --
 *     including a peer index moved backwards past ours -- is corruption, never
 *     an empty or a full ring.
 *   - Clamped spans. No copy ever exceeds the validated span, so no call
 *     touches a byte outside data[0, capacity), whatever the indices hold. A
 *     corrupt span moves no bytes: the byte-stream calls return 0, the
 *     occupancy queries clamp to the capacity, and wasmos_ringbuf_avail /
 *     _space report it as WASMOS_ERR_LIBSYS_RING_CORRUPT.
 *   - Distinct record results. wasmos_ringbuf_read_record returns the record's
 *     length (0 is a real zero-length record), or WASMOS_ERR_LIBSYS_RING_EMPTY,
 *     WASMOS_ERR_LIBSYS_RING_CORRUPT or WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE,
 *     so a consumer tells an idle peer from a broken one.
 *   - Copy out, then check. A record's length prefix is copied into private
 *     memory once and validated there; no field is fetched from shared memory
 *     twice.
 * Received bytes remain untrusted input: the core guarantees where they come
 * from, not what they say.
 *
 * Index primitives: wasmos_ringbuf_avail / _space (validated, in whole units
 * of the caller's item size), _produce / _consume (advance a shadow without
 * publishing), _publish / _publish_read (one release store of a shadow), and
 * _write_record_deferred (a record stored without publishing). They let a
 * slot-indexed ring and batched submission reuse this validation instead of
 * repeating the index arithmetic (docs/architecture/33-completion-ports.md).
 *
 * Header-only (static inline), matching the rest of libsys. Depends only on
 * <stdint.h>, the generated packed error codes (abi/errors.yaml, libsys
 * domain) and clang/gcc atomic + memcpy builtins. */

#include <stdint.h>

#include "../../../../abi/generated/c/wasmos_status.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WASMOS_RINGBUF_MAGIC 0x474E5257u /* 'WRNG' (little-endian) */
/* Version 1 covers the waiter words (space_wanted, space_answered): they
 * occupy bytes that were reserved padding, which every party zeroes or
 * ignores, so the layout and every older field are unchanged. A producer
 * that never arms leaves space_wanted at its initial value, so the consumer
 * never answers; unequal garbage in the two words costs one spurious
 * doorbell, never a lost byte. A producer that parks on the wait needs a
 * consumer that answers it: wasmos/net.h and net-stack, the one pair that
 * uses the words, ship in the same image. */
#define WASMOS_RINGBUF_VERSION 1u
#define WASMOS_RINGBUF_HDR_BYTES 64u

/* Header flags. Either party may set these; they are advisory state, not part
 * of the index protocol. */
#define WASMOS_RINGBUF_FLAG_PEER_CLOSED (1u << 0)      /* other end went away */
#define WASMOS_RINGBUF_FLAG_RESET (1u << 1)            /* stream reset/aborted */
#define WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED (1u << 2) /* producer dropped data */

/* Shared header, fixed 64 bytes. The producer's words (`write`,
 * `space_wanted`) and the consumer's (`read`, `space_answered`) are kept far
 * apart within the header so the two owners touch different words; the
 * reserved padding also leaves room to grow the ABI (stats, close/reset
 * detail) without re-cutting the header size. Every word but `flags` has one
 * writer. */
typedef struct __attribute__((packed, aligned(64))) wasmos_ringbuf_hdr {
    uint32_t magic;          /* +0  WASMOS_RINGBUF_MAGIC */
    uint16_t version;        /* +4  WASMOS_RINGBUF_VERSION */
    uint16_t hdr_bytes;      /* +6  = WASMOS_RINGBUF_HDR_BYTES (64) */
    uint32_t capacity;       /* +8  data-region bytes; power of two */
    uint32_t flags;          /* +12 WASMOS_RINGBUF_FLAG_* */
    uint32_t write;          /* +16 producer-owned, free-running */
    uint32_t space_wanted;   /* +20 producer-owned: wasmos_ringbuf_arm_space */
    uint32_t _pad_w[6];      /* +24 pad producer/consumer words apart */
    uint32_t read;           /* +48 consumer-owned, free-running */
    uint32_t space_answered; /* +52 consumer-owned: wasmos_ringbuf_space_waiter */
    uint32_t _pad_r[2];      /* +56 pad to 64 bytes total */
} wasmos_ringbuf_hdr_t;

_Static_assert(sizeof(wasmos_ringbuf_hdr_t) == WASMOS_RINGBUF_HDR_BYTES,
               "wasmos_ringbuf_hdr_t must be exactly 64 bytes");

/* The largest data capacity a ring may have. Spans are reported as int32_t
 * (wasmos_ringbuf_avail / _space, read_record lengths), so every count must fit
 * one; 1 GiB is far beyond any transfer buffer a ring lives in. */
#define WASMOS_RINGBUF_MAX_CAPACITY (1u << 30)

/* Live handle onto a region. Pointers reference into the caller's mapping; the
 * handle itself is private per party (not shared), lives as long as the party
 * uses the ring, and is rebuilt with attach() whenever the region is
 * (re)mapped. A copy of a handle is a second, independent set of shadows:
 * after a copy, use only one of the two.
 *
 * `my_read` is the consumer's shadow of `read`, `my_write` the producer's of
 * `write`; each party uses only its own. Both are loaded from the header at
 * init/attach -- the one time a party reads its own index from shared memory. */
typedef struct {
    wasmos_ringbuf_hdr_t* hdr;  /* region base */
    uint8_t* data;              /* region base + hdr_bytes */
    uint32_t capacity;          /* cached hdr->capacity (power of two), never re-read */
    uint32_t my_read;           /* consumer: next byte to read */
    uint32_t my_write;          /* producer: next byte to write */
    void (*notify)(void* user); /* doorbell (backend-supplied), may be NULL */
    void* notify_user;
} wasmos_ringbuf_t;

/* --- sizing / validation helpers --- */

/* 1 if x is a power of two, else 0. Zero is NOT a power of two here, which is
 * what makes this usable as the capacity check on its own: the `pos & (cap - 1)`
 * indexing the whole ring depends on, and the full/empty distinction, both
 * require a non-zero power-of-two capacity. */
static inline int32_t wasmos_ringbuf_is_pow2(uint32_t x) {
    return x != 0u && (x & (x - 1u)) == 0u;
}

/* Total region bytes a ring with the given data capacity needs. Use this to
 * size the backing buffer (e.g. wasmos_xfer_buffer_acquire). */
static inline uint32_t wasmos_ringbuf_bytes_for(uint32_t capacity) {
    return WASMOS_RINGBUF_HDR_BYTES + capacity;
}

/* --- setup --- */

/* Initialize a fresh ring in [base, base+region_bytes): write the header, zero
 * the indices, and build the handle. Call this once, on the party that creates
 * the region (typically the producer/owner) before the peer attaches. capacity
 * must be a power of two no larger than WASMOS_RINGBUF_MAX_CAPACITY and must
 * fit: region_bytes >= hdr + capacity. Returns 0 on success, or
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL handle or base, a capacity that is not
 * such a power of two, or a region too small. */
static inline int32_t wasmos_ringbuf_init(wasmos_ringbuf_t* rb, void* base, uint32_t region_bytes,
                                          uint32_t capacity) {
    if (rb == 0 || base == 0)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (!wasmos_ringbuf_is_pow2(capacity) || capacity > WASMOS_RINGBUF_MAX_CAPACITY)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (region_bytes < wasmos_ringbuf_bytes_for(capacity))
        return WASMOS_ERR_LIBSYS_BAD_ARGS;

    wasmos_ringbuf_hdr_t* hdr = (wasmos_ringbuf_hdr_t*)base;
    hdr->capacity = capacity;
    hdr->flags = 0u;
    hdr->write = 0u;
    hdr->read = 0u;
    hdr->space_wanted = 0u;
    hdr->space_answered = 0u;
    hdr->version = (uint16_t)WASMOS_RINGBUF_VERSION;
    hdr->hdr_bytes = (uint16_t)WASMOS_RINGBUF_HDR_BYTES;
    /* Publish magic last (release): a peer that sees the magic sees a fully
     * formed header behind it. */
    __atomic_store_n(&hdr->magic, WASMOS_RINGBUF_MAGIC, __ATOMIC_RELEASE);

    rb->hdr = hdr;
    rb->data = (uint8_t*)base + WASMOS_RINGBUF_HDR_BYTES;
    rb->capacity = capacity;
    rb->my_read = 0u;
    rb->my_write = 0u;
    rb->notify = 0;
    rb->notify_user = 0;
    return 0;
}

/* Build a handle onto an already-initialized ring (the peer's view, or a
 * re-map after the region moved in the local address space). Validates the
 * header (magic/version/hdr_bytes and a power-of-two capacity no larger than
 * WASMOS_RINGBUF_MAX_CAPACITY that fits) and loads both shadows from the
 * header's indices without validating them: a pair that is already corrupt is
 * reported by the first call that uses it. Writes no shared state. Returns 0
 * on success, or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL handle or base, a header
 * that is not a valid ring, or one that does not fit region_bytes. */
static inline int32_t wasmos_ringbuf_attach(wasmos_ringbuf_t* rb, void* base,
                                            uint32_t region_bytes) {
    if (rb == 0 || base == 0)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    wasmos_ringbuf_hdr_t* hdr = (wasmos_ringbuf_hdr_t*)base;
    if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != WASMOS_RINGBUF_MAGIC)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (hdr->version != (uint16_t)WASMOS_RINGBUF_VERSION)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (hdr->hdr_bytes != (uint16_t)WASMOS_RINGBUF_HDR_BYTES)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    uint32_t capacity = hdr->capacity;
    if (!wasmos_ringbuf_is_pow2(capacity) || capacity > WASMOS_RINGBUF_MAX_CAPACITY)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (region_bytes < wasmos_ringbuf_bytes_for(capacity))
        return WASMOS_ERR_LIBSYS_BAD_ARGS;

    rb->hdr = hdr;
    rb->data = (uint8_t*)base + WASMOS_RINGBUF_HDR_BYTES;
    rb->capacity = capacity;
    rb->my_read = __atomic_load_n(&hdr->read, __ATOMIC_ACQUIRE);
    rb->my_write = __atomic_load_n(&hdr->write, __ATOMIC_ACQUIRE);
    rb->notify = 0;
    rb->notify_user = 0;
    return 0;
}

/* Install the doorbell this ring rings on an empty->non-empty edge. PRODUCER
 * side only: nothing on the consumer path calls `notify`. The callback is
 * invoked synchronously from inside wasmos_ringbuf_write_signal /
 * _write_record_signal, so it runs with the producer's bytes already published
 * and must not re-enter this ring. `notify` may be NULL to disable signalling;
 * both init() and attach() leave it that way, so a producer that wants a
 * doorbell must call this after either. The handle is private per party, so this
 * writes no shared state and needs no ordering. */
static inline void wasmos_ringbuf_set_notify(wasmos_ringbuf_t* rb, void (*notify)(void* user),
                                             void* user) {
    rb->notify = notify;
    rb->notify_user = user;
}

/* --- validated spans (internal) ---
 *
 * Not part of the API (the `__` marks them private). Each loads the PEER's
 * index once, with acquire, and measures it against the caller's own shadow
 * and the cached capacity. A span over the capacity -- a peer index more than
 * a capacity ahead, or one moved backwards past the shadow, which unsigned
 * subtraction turns into a huge span -- is corruption: they return 0 and leave
 * *out untouched. Otherwise they return 1 with the span in *out, which is
 * then <= capacity, the bound every copy below relies on. */

/* CONSUMER: bytes the producer published past my_read. */
static inline int32_t wasmos_ringbuf__readable(const wasmos_ringbuf_t* rb, uint32_t* out) {
    uint32_t w = __atomic_load_n(&rb->hdr->write, __ATOMIC_ACQUIRE);
    uint32_t n = w - rb->my_read;
    if (n > rb->capacity)
        return 0;
    *out = n;
    return 1;
}

/* PRODUCER: bytes of room before my_write would overrun `peer_read`, a value
 * of the consumer's `read` the caller loaded once. */
static inline int32_t wasmos_ringbuf__room(const wasmos_ringbuf_t* rb, uint32_t peer_read,
                                           uint32_t* out) {
    uint32_t used = rb->my_write - peer_read;
    if (used > rb->capacity)
        return 0;
    *out = rb->capacity - used;
    return 1;
}

/* PRODUCER: wasmos_ringbuf__room against an acquire load of `read`, which
 * orders the consumer's copies out before this producer's stores over them. */
static inline int32_t wasmos_ringbuf__writable(const wasmos_ringbuf_t* rb, uint32_t* out) {
    return wasmos_ringbuf__room(rb, __atomic_load_n(&rb->hdr->read, __ATOMIC_ACQUIRE), out);
}

/* --- occupancy queries (safe from either side) ---
 *
 * All four acquire-load BOTH shared indices, so either party may call any of
 * them; they read no shadow, so they describe what has been published. What
 * they cannot give is a stable answer: the peer owns one of the two indices and
 * may advance it at any moment. The result is therefore a bound, not a fact, and
 * only in the direction each party controls -- a producer's view of `free` can
 * only grow behind its back, a consumer's view of `used` likewise. A span over
 * the capacity is clamped to it, so a corrupt ring looks full and never yields
 * a count larger than the ring; wasmos_ringbuf_avail / _space tell corruption
 * apart. Code that needs an exact count must take it from the return value of
 * the write/read that actually moved the data, never from these. */

/* Bytes currently queued (published but not yet consumed), at most the
 * capacity. Acquire-loads both indices so it is correct whether the caller is
 * producer or consumer. */
static inline uint32_t wasmos_ringbuf_used(const wasmos_ringbuf_t* rb) {
    uint32_t w = __atomic_load_n(&rb->hdr->write, __ATOMIC_ACQUIRE);
    uint32_t r = __atomic_load_n(&rb->hdr->read, __ATOMIC_ACQUIRE);
    uint32_t used = w - r; /* unsigned wrap is intentional and correct */
    return used > rb->capacity ? rb->capacity : used;
}

static inline uint32_t wasmos_ringbuf_free(const wasmos_ringbuf_t* rb) {
    return rb->capacity - wasmos_ringbuf_used(rb);
}

static inline int32_t wasmos_ringbuf_is_empty(const wasmos_ringbuf_t* rb) {
    return wasmos_ringbuf_used(rb) == 0u;
}

static inline int32_t wasmos_ringbuf_is_full(const wasmos_ringbuf_t* rb) {
    return wasmos_ringbuf_used(rb) == rb->capacity;
}

/* --- index primitives ---
 *
 * The building blocks of a ring whose items are not byte-stream copies: a
 * slot-indexed ring (indices count fixed-size slots and `capacity` is the slot
 * count) and batched submission, which stores several records and publishes
 * them with one release store (docs/architecture/33-completion-ports.md). The
 * caller owns the item layout; these own every index check. `unit` is the
 * item size in index steps: 1 for a slot-indexed ring, the item's bytes for
 * fixed-size items in a byte ring. A unit of 0 is WASMOS_ERR_LIBSYS_BAD_ARGS. */

/* CONSUMER: whole units published past my_read, or
 * WASMOS_ERR_LIBSYS_RING_CORRUPT. */
static inline int32_t wasmos_ringbuf_avail(const wasmos_ringbuf_t* rb, uint32_t unit) {
    uint32_t n = 0u;
    if (unit == 0u)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (!wasmos_ringbuf__readable(rb, &n))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    return (int32_t)(n / unit);
}

/* PRODUCER: whole units of room past my_write, or
 * WASMOS_ERR_LIBSYS_RING_CORRUPT. */
static inline int32_t wasmos_ringbuf_space(const wasmos_ringbuf_t* rb, uint32_t unit) {
    uint32_t n = 0u;
    if (unit == 0u)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    if (!wasmos_ringbuf__writable(rb, &n))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    return (int32_t)(n / unit);
}

/* PRODUCER: advance my_write by `n` index steps after the caller has written
 * the items behind it, without publishing; the peer sees nothing until
 * wasmos_ringbuf_publish. Returns 0; WASMOS_ERR_LIBSYS_BAD_ARGS when `n`
 * exceeds the room (re-checked here), with nothing advanced; or
 * WASMOS_ERR_LIBSYS_RING_CORRUPT. */
static inline int32_t wasmos_ringbuf_produce(wasmos_ringbuf_t* rb, uint32_t n) {
    uint32_t room = 0u;
    if (!wasmos_ringbuf__writable(rb, &room))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    if (n > room)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    rb->my_write += n;
    return 0;
}

/* PRODUCER: publish my_write with one release store, so every item produced
 * before it is visible to a consumer that acquire-loads `write`. */
static inline void wasmos_ringbuf_publish(wasmos_ringbuf_t* rb) {
    __atomic_store_n(&rb->hdr->write, rb->my_write, __ATOMIC_RELEASE);
}

/* CONSUMER: advance my_read by `n` index steps after the caller has copied
 * the items out, without publishing; the producer may not reuse their space
 * until wasmos_ringbuf_publish_read. Returns 0; WASMOS_ERR_LIBSYS_BAD_ARGS when
 * `n` exceeds what is published (re-checked here), with nothing advanced; or
 * WASMOS_ERR_LIBSYS_RING_CORRUPT. */
static inline int32_t wasmos_ringbuf_consume(wasmos_ringbuf_t* rb, uint32_t n) {
    uint32_t avail = 0u;
    if (!wasmos_ringbuf__readable(rb, &avail))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    if (n > avail)
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    rb->my_read += n;
    return 0;
}

/* CONSUMER: publish my_read with one release store, after the copies out of
 * every consumed item, so the producer never overwrites a byte still being
 * read. */
static inline void wasmos_ringbuf_publish_read(wasmos_ringbuf_t* rb) {
    __atomic_store_n(&rb->hdr->read, rb->my_read, __ATOMIC_RELEASE);
}

/* --- flags ---
 *
 * Either party may read or set these; they sit outside the index protocol, so
 * setting one neither publishes data nor orders anything relative to it. set
 * ORs the mask in atomically and never clears, so a flag raised is permanent for
 * the life of the region -- there is no clear operation, by design: these record
 * that something happened (the peer closed, data was dropped), and un-recording
 * it would lose the only evidence. Reading is an acquire load and gives a
 * snapshot the peer may already have added to. */

static inline uint32_t wasmos_ringbuf_flags(const wasmos_ringbuf_t* rb) {
    return __atomic_load_n(&rb->hdr->flags, __ATOMIC_ACQUIRE);
}

/* Both sides may raise flags at once; the atomic OR keeps either's bits. A
 * guest built with atomics compiles it to i32.atomic.rmw.or
 * (docs/architecture/06-memory-management.md, "WASM Atomics"), so a WASM
 * party may raise flags as well as a native one. Completion channels do not
 * use `flags`: their close and failure travel in-band, as records that carry
 * a token and an order a flag bit cannot
 * (docs/architecture/33-completion-ports.md). */
static inline void wasmos_ringbuf_set_flags(wasmos_ringbuf_t* rb, uint32_t mask) {
    __atomic_or_fetch(&rb->hdr->flags, mask, __ATOMIC_RELEASE);
}

/* --- waiting for room ---
 *
 * A producer that finds the ring full and has more to write waits for the
 * consumer to free space; the ring's transport carries the wakeup (for a TCP
 * socket, NET_IPC_TX_SPACE_NOTIFY, docs/architecture/22). The header records
 * the wait so the consumer knows to send one. The producer arms it
 * (wasmos_ringbuf_arm_space) and only then re-reads the free space, parking
 * only when that re-read still finds the ring full. The consumer, after
 * advancing `read`, asks whether a wait is armed (wasmos_ringbuf_space_waiter)
 * and wakes the producer when it is. A wait is armed while `space_wanted`
 * differs from `space_answered`: the producer bumps the one, the consumer
 * copies it into the other, so each word has one writer and neither side
 * needs an atomic read-modify-write.
 *
 * No wakeup is lost. The producer's arm is a sequentially consistent store
 * followed by a sequentially consistent load of `read`; the consumer's check
 * follows its store of `read` with a sequentially consistent fence and load of
 * `space_wanted`. In the single total order of those operations one side's
 * store comes first, so either the producer's re-read sees the space freed or
 * the consumer sees the wait armed. In a WASM guest, where the fence is
 * deleted at link time, every atomic access is itself sequentially consistent,
 * which gives the same order. A peer that corrupts these words costs only its
 * own wakeups. */

/* PRODUCER: arms a wait for room, then returns the ring's free bytes read
 * after the arm. 0 means the consumer answers the wait after it next frees
 * space; more than 0 means space was freed meanwhile -- write it, and arm
 * again if the ring fills. The wait stays armed either way, so a producer
 * woken must re-read the ring rather than assume room. Arming twice before an
 * answer is one wait. A corrupt `read` reads as no room: the producer waits,
 * and a consumer that corrupted the ring costs only its own data. */
static inline uint32_t wasmos_ringbuf_arm_space(wasmos_ringbuf_t* rb) {
    uint32_t room = 0u;
    uint32_t wanted = __atomic_load_n(&rb->hdr->space_wanted, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&rb->hdr->space_wanted, wanted, __ATOMIC_SEQ_CST);
    uint32_t r = __atomic_load_n(&rb->hdr->read, __ATOMIC_SEQ_CST);
    if (!wasmos_ringbuf__room(rb, r, &room))
        return 0u;
    return room;
}

/* CONSUMER, after advancing `read`: 1 when the producer armed a wait for room
 * since the last answer -- the caller wakes it -- and the wait is answered;
 * else 0. */
static inline int32_t wasmos_ringbuf_space_waiter(wasmos_ringbuf_t* rb) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t wanted = __atomic_load_n(&rb->hdr->space_wanted, __ATOMIC_SEQ_CST);
    if (wanted == __atomic_load_n(&rb->hdr->space_answered, __ATOMIC_RELAXED)) {
        return 0;
    }
    __atomic_store_n(&rb->hdr->space_answered, wanted, __ATOMIC_RELAXED);
    return 1;
}

/* --- waking a parked consumer ---
 *
 * A consumer that parks on a doorbell (a notification endpoint, docs/
 * architecture/09, "Notify Grants") drains the ring until it is empty and then
 * waits; the producer rings the doorbell only when the consumer may be parked,
 * so a burst of records costs one wakeup, not one per record. The producer
 * publishes a batch with wasmos_ringbuf_publish_wake, which says whether the
 * consumer had already read everything published before the batch; only then
 * can it be parked, and only then is the doorbell rung. The consumer, once a
 * read finds the ring empty, calls wasmos_ringbuf_park_ready before it parks,
 * and drains again when that finds a record.
 *
 * No wakeup is lost. The producer's publish is a sequentially consistent
 * store of `write` followed by a sequentially consistent load of `read`; the
 * consumer's check is a sequentially consistent store of `read` followed by a
 * sequentially consistent load of `write`. In the single total order of those
 * operations one side's store comes first: either the consumer's load sees the
 * batch and it drains again, or the producer's load sees `read` at the end of
 * the earlier records and it rings. The doorbell keeps a ring until the
 * consumer takes it, so a ring that lands while the consumer still drains
 * costs one spurious wake. A peer that corrupts the indices costs only its own
 * wakeups. */

/* PRODUCER: publish my_write, where `since` is the `write` index published
 * before the records of this batch (my_write before the first of them). 1
 * when the consumer had read up to `since` -- it may be parked, and the
 * caller rings its doorbell -- else 0: the consumer has records of an earlier
 * batch still to read and reads this batch in the same drain. A `read` that
 * is not within a capacity behind `since` is reported as 1. Publishing
 * nothing new (my_write == since) returns 0. */
static inline int32_t wasmos_ringbuf_publish_wake(wasmos_ringbuf_t* rb, uint32_t since) {
    if (rb->my_write == since)
        return 0;
    __atomic_store_n(&rb->hdr->write, rb->my_write, __ATOMIC_SEQ_CST);
    uint32_t r = __atomic_load_n(&rb->hdr->read, __ATOMIC_SEQ_CST);
    uint32_t behind = since - r;
    return (behind == 0u || behind > rb->capacity) ? 1 : 0;
}

/* CONSUMER, after a read found the ring empty and before parking on the
 * doorbell: publishes my_read once more, in the sequentially consistent order
 * wasmos_ringbuf_publish_wake pairs with, and reloads `write`. 1 when the ring
 * is still empty -- park; a producer that publishes from here on rings -- else
 * 0: records arrived, drain again. A corrupt `write` reports 1: parking is
 * all a consumer can do with a ring it cannot read. */
static inline int32_t wasmos_ringbuf_park_ready(wasmos_ringbuf_t* rb) {
    __atomic_store_n(&rb->hdr->read, rb->my_read, __ATOMIC_SEQ_CST);
    uint32_t w = __atomic_load_n(&rb->hdr->write, __ATOMIC_SEQ_CST);
    uint32_t n = w - rb->my_read;
    return (n == 0u || n > rb->capacity) ? 1 : 0;
}

/* --- internal copy helpers (wraparound-aware) ---
 *
 * Not part of the API (the `__` marks them private). Each splits one logical
 * copy of `n` bytes at the capacity boundary into at most two memcpys. `n` must
 * already be bounded by a validated span (wasmos_ringbuf__readable /
 * __writable), which is at most the capacity: these do no bounds checking of
 * their own beyond the wrap split, and an `n` larger than the capacity would
 * run past the data region. Neither touches an index or issues a barrier --
 * the caller owns the acquire-load-before / release-store-after discipline
 * that makes the copy visible in the right order. */

static inline void wasmos_ringbuf__store(wasmos_ringbuf_t* rb, uint32_t wpos, const uint8_t* src,
                                         uint32_t n) {
    uint32_t cap = rb->capacity;
    uint32_t off = wpos & (cap - 1u);
    uint32_t first = cap - off;
    if (first > n)
        first = n;
    __builtin_memcpy(rb->data + off, src, first);
    if (n > first)
        __builtin_memcpy(rb->data, src + first, n - first);
}

static inline void wasmos_ringbuf__load(const wasmos_ringbuf_t* rb, uint32_t rpos, uint8_t* dst,
                                        uint32_t n) {
    uint32_t cap = rb->capacity;
    uint32_t off = rpos & (cap - 1u);
    uint32_t first = cap - off;
    if (first > n)
        first = n;
    __builtin_memcpy(dst, rb->data + off, first);
    if (n > first)
        __builtin_memcpy(dst + first, rb->data, n - first);
}

/* --- producer: byte stream --- */

/* Write up to `len` bytes; copies min(len, free) and returns that count (a
 * short write means the ring was near full — that IS the flow control). A
 * corrupt `read` moves nothing and returns 0 (wasmos_ringbuf_space tells it
 * from a full ring). Does not ring the doorbell; use wasmos_ringbuf_write_signal
 * for that. */
static inline uint32_t wasmos_ringbuf_write(wasmos_ringbuf_t* rb, const void* src, uint32_t len) {
    uint32_t freeb = 0u;
    if (!wasmos_ringbuf__writable(rb, &freeb))
        return 0u;
    uint32_t n = (len < freeb) ? len : freeb;
    if (n != 0u) {
        wasmos_ringbuf__store(rb, rb->my_write, (const uint8_t*)src, n);
        rb->my_write += n;
        wasmos_ringbuf_publish(rb);
    }
    return n;
}

/* --- consumer: byte stream ---
 *
 * Each returns the count it moved: 0 when the ring is empty, and 0 when the
 * producer's `write` is corrupt (wasmos_ringbuf_avail tells the two apart). */

/* Copy up to `len` bytes out and advance the read index; returns the count
 * copied. */
static inline uint32_t wasmos_ringbuf_read(wasmos_ringbuf_t* rb, void* dst, uint32_t len) {
    uint32_t used = 0u;
    if (!wasmos_ringbuf__readable(rb, &used))
        return 0u;
    uint32_t n = (len < used) ? len : used;
    if (n != 0u) {
        wasmos_ringbuf__load(rb, rb->my_read, (uint8_t*)dst, n);
        rb->my_read += n;
        wasmos_ringbuf_publish_read(rb);
    }
    return n;
}

/* Copy up to `len` bytes out WITHOUT advancing the read index; returns the
 * count copied. Useful to inspect a length prefix before committing. */
static inline uint32_t wasmos_ringbuf_peek(const wasmos_ringbuf_t* rb, void* dst, uint32_t len) {
    uint32_t used = 0u;
    if (!wasmos_ringbuf__readable(rb, &used))
        return 0u;
    uint32_t n = (len < used) ? len : used;
    if (n != 0u)
        wasmos_ringbuf__load(rb, rb->my_read, (uint8_t*)dst, n);
    return n;
}

/* Discard up to `len` bytes from the front; returns the count skipped. */
static inline uint32_t wasmos_ringbuf_skip(wasmos_ringbuf_t* rb, uint32_t len) {
    uint32_t used = 0u;
    if (!wasmos_ringbuf__readable(rb, &used))
        return 0u;
    uint32_t n = (len < used) ? len : used;
    if (n != 0u) {
        rb->my_read += n;
        wasmos_ringbuf_publish_read(rb);
    }
    return n;
}

/* --- datagram framing (length-prefixed records) --- */

/* Store one record -- a 4-byte little-endian length prefix followed by the
 * payload -- and advance my_write past it WITHOUT publishing: the consumer
 * sees it, whole, at the next wasmos_ringbuf_publish (or the next write that
 * publishes). Records stored this way are published together by one release
 * store. Returns `len`; WASMOS_ERR_LIBSYS_RING_FULL when the record (4 + len
 * bytes) does not fit the room left now, which returns as the consumer drains;
 * WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE when it exceeds the capacity and can
 * never fit; or WASMOS_ERR_LIBSYS_RING_CORRUPT. Nothing is stored on failure. */
static inline int32_t wasmos_ringbuf_write_record_deferred(wasmos_ringbuf_t* rb, const void* src,
                                                           uint32_t len) {
    uint32_t need = len + 4u;
    uint32_t freeb = 0u;
    if (need < len || need > rb->capacity)
        return WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE;
    if (!wasmos_ringbuf__writable(rb, &freeb))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    if (need > freeb)
        return WASMOS_ERR_LIBSYS_RING_FULL;

    uint8_t hdr[4];
    hdr[0] = (uint8_t)(len & 0xFFu);
    hdr[1] = (uint8_t)((len >> 8) & 0xFFu);
    hdr[2] = (uint8_t)((len >> 16) & 0xFFu);
    hdr[3] = (uint8_t)((len >> 24) & 0xFFu);
    wasmos_ringbuf__store(rb, rb->my_write, hdr, 4u);
    if (len != 0u)
        wasmos_ringbuf__store(rb, rb->my_write + 4u, (const uint8_t*)src, len);
    rb->my_write += need;
    return (int32_t)len;
}

/* Write one record and publish it: wasmos_ringbuf_write_record_deferred, then
 * one release store of `write`, so a consumer that sees the prefix always has
 * the full payload behind it. Returns as _deferred does; on failure nothing is
 * published (records stored earlier with _deferred stay unpublished). */
static inline int32_t wasmos_ringbuf_write_record(wasmos_ringbuf_t* rb, const void* src,
                                                  uint32_t len) {
    int32_t rc = wasmos_ringbuf_write_record_deferred(rb, src, len);
    if (rc >= 0)
        wasmos_ringbuf_publish(rb);
    return rc;
}

/* Peek the length of the record at the front without consuming it. Returns 1
 * and sets *out_len when a full length prefix is present, 0 when fewer than 4
 * bytes are queued or the producer's `write` is corrupt. The length is the
 * peer's claim: wasmos_ringbuf_read_record is what validates it. */
static inline int32_t wasmos_ringbuf_peek_record_len(const wasmos_ringbuf_t* rb,
                                                     uint32_t* out_len) {
    uint8_t hdr[4];
    if (wasmos_ringbuf_peek(rb, hdr, 4u) != 4u)
        return 0;
    uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) |
                   ((uint32_t)hdr[3] << 24);
    if (out_len)
        *out_len = len;
    return 1;
}

/* Read one record into dst (capacity `max`). On success consumes the whole
 * record (prefix + payload), sets *out_len to the record length, and returns
 * that length (>= 0; 0 is a real zero-length record). Otherwise nothing is
 * consumed, and it returns:
 *   WASMOS_ERR_LIBSYS_RING_EMPTY: nothing is published past the consumer's
 *     position (*out_len untouched);
 *   WASMOS_ERR_LIBSYS_RING_CORRUPT: the producer's `write` is invalid, or the
 *     bytes at the front cannot be a record a correct producer published -- a
 *     partial prefix, or a length whose record runs past what is published or
 *     past the capacity (*out_len untouched; the bogus length is not
 *     reported);
 *   WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE: the record is longer than `max`;
 *     *out_len is set to its length, so the caller can grow its buffer and
 *     retry, or drop it with wasmos_ringbuf_skip(rb, 4 + len).
 * The prefix is copied out once and validated in private memory; the payload
 * goes straight to dst, and `read` is published only after it is copied. */
static inline int32_t wasmos_ringbuf_read_record(wasmos_ringbuf_t* rb, void* dst, uint32_t max,
                                                 uint32_t* out_len) {
    uint32_t avail = 0u;
    if (!wasmos_ringbuf__readable(rb, &avail))
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    if (avail == 0u)
        return WASMOS_ERR_LIBSYS_RING_EMPTY;
    /* A correct producer publishes a record whole (write_record), so a
     * published span shorter than a prefix, or shorter than the record its
     * prefix names, is a forged or truncated stream. */
    if (avail < 4u)
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    uint8_t prefix[4];
    wasmos_ringbuf__load(rb, rb->my_read, prefix, 4u);
    uint32_t len = (uint32_t)prefix[0] | ((uint32_t)prefix[1] << 8) | ((uint32_t)prefix[2] << 16) |
                   ((uint32_t)prefix[3] << 24);
    uint32_t need = len + 4u;
    if (need < 4u || need > avail)
        return WASMOS_ERR_LIBSYS_RING_CORRUPT;
    if (out_len)
        *out_len = len;
    if (len > max)
        return WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE;
    if (len != 0u)
        wasmos_ringbuf__load(rb, rb->my_read + 4u, (uint8_t*)dst, len);
    rb->my_read += need;
    wasmos_ringbuf_publish_read(rb);
    return (int32_t)len;
}

/* --- doorbell edge helpers --- */
/*
 * Edge-triggered signalling with the lost-wakeup discipline: the PRODUCER
 * publishes its bytes THEN, if the ring was empty before, rings the doorbell
 * (empty->non-empty edge). The CONSUMER, symmetrically, must re-check occupancy
 * AFTER arming its wait so a signal that raced the arm is not lost — that
 * re-check lives in the IPC/wait layer, not in this pure core.
 */

/* write() a byte run and ring the doorbell if this write took the ring from
 * empty to non-empty. Returns bytes written. */
static inline uint32_t wasmos_ringbuf_write_signal(wasmos_ringbuf_t* rb, const void* src,
                                                   uint32_t len) {
    uint32_t before = wasmos_ringbuf_used(rb);
    uint32_t n = wasmos_ringbuf_write(rb, src, len);
    if (before == 0u && n != 0u && rb->notify)
        rb->notify(rb->notify_user);
    return n;
}

/* write_record() and ring the doorbell on the empty->non-empty edge. Returns
 * the _write_record result. */
static inline int32_t wasmos_ringbuf_write_record_signal(wasmos_ringbuf_t* rb, const void* src,
                                                         uint32_t len) {
    uint32_t before = wasmos_ringbuf_used(rb);
    int32_t rc = wasmos_ringbuf_write_record(rb, src, len);
    if (before == 0u && rc >= 0 && rb->notify)
        rb->notify(rb->notify_user);
    return rc;
}

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_RINGBUF_H */