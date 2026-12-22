/* vt_ttydev.h - the vt's open /dev/tty descriptors.
 *
 * vt serves the sysfs STREAM devices/char/tty (docs/architecture/40-sysfs.md,
 * "Owner Streams" and "`tty`"); every OPEN sysfs forwards and vt accepts is one
 * vt_ttydev_t, bound for its life to the opener's controlling slot. This
 * module holds the descriptors and their input; the IPC is vt_main.c's.
 *
 * Input is duplicated (19-virtual-terminal.md, "Line Discipline"): every byte
 * the slot's line discipline commits goes to the slot's own queue, which the
 * shell reads, and through vt_ttydev_commit to each descriptor bound to that
 * slot, each with a queue of its own. No reader takes a byte from another. A
 * full queue drops the byte, as the slot's own queue does.
 *
 * A descriptor is named by the sysfs that opened it (its owner endpoint) and
 * sysfs's stream id, which is unique among that sysfs's open descriptors. A
 * READ that finds the queue empty waits in the descriptor (one at a time,
 * since fs-manager forwards a client's requests in order) until a byte is
 * committed, the slot closes, or the descriptor does.
 *
 * Descriptors are a linked list allocated from the libc heap, so their number
 * is not a compile-time ceiling. The vt is single-threaded; nothing locks. */
#ifndef WASMOS_VT_TTYDEV_H
#define WASMOS_VT_TTYDEV_H

#include <stdint.h>

/* Bytes one descriptor queues before it drops input: the slot queue's size
 * (vt_tty_t.input_q). */
#define VT_TTYDEV_QUEUE 256u

/* The READ a descriptor holds while its queue is empty: what vt needs to
 * answer it later. */
typedef struct {
    int32_t request_id;
    int32_t data_buffer;
    uint32_t len;
} vt_ttydev_wait_t;

typedef struct vt_ttydev {
    struct vt_ttydev* next;
    int32_t sysfs_ep; /* the sysfs that opened it, which every answer goes to */
    uint32_t stream;  /* sysfs's id for it */
    uint32_t slot;    /* the opener's controlling slot */
    /* The slot closed (a pseudo slot's master ended): READ is end of file and
     * WRITE is refused from now on. */
    uint8_t hung_up;
    uint8_t waiting; /* `wait` holds a READ */
    vt_ttydev_wait_t wait;
    uint16_t q_head;
    uint16_t q_len;
    uint8_t q[VT_TTYDEV_QUEUE];
} vt_ttydev_t;

typedef struct {
    vt_ttydev_t* head;
} vt_ttydevs_t;

/* Record a descriptor bound to `slot`. Returns it, or NULL when the heap
 * cannot hold it. */
vt_ttydev_t* vt_ttydev_open(vt_ttydevs_t* devs, int32_t sysfs_ep, uint32_t stream, uint32_t slot);

/* The descriptor `sysfs_ep` knows as `stream`, or NULL. */
vt_ttydev_t* vt_ttydev_find(vt_ttydevs_t* devs, int32_t sysfs_ep, uint32_t stream);

/* Forget a descriptor and free it; a READ it held is dropped unanswered. */
void vt_ttydev_close(vt_ttydevs_t* devs, vt_ttydev_t* dev);

/* Forget every descriptor opened by a sysfs other than `keep_ep` (-1 forgets
 * all): a sysfs that ended took its descriptors with it, and a new one starts
 * with none. Returns how many were forgotten. */
uint32_t vt_ttydev_forget_others(vt_ttydevs_t* devs, int32_t keep_ep);

/* One byte the line discipline of `slot` committed: queue it on every
 * descriptor bound to that slot. */
void vt_ttydev_commit(vt_ttydevs_t* devs, uint32_t slot, uint8_t ch);

/* The slot `slot` closed: every descriptor bound to it hangs up. */
void vt_ttydev_hangup_slot(vt_ttydevs_t* devs, uint32_t slot);

/* Copy up to `cap` queued bytes, oldest first, into `out`, leaving them
 * queued. Returns the count. */
uint32_t vt_ttydev_peek(const vt_ttydev_t* dev, uint8_t* out, uint32_t cap);

/* Remove the `n` oldest queued bytes (at most as many as are queued): those a
 * READ answer carried, once it was sent. */
void vt_ttydev_drop(vt_ttydev_t* dev, uint32_t n);

/* Take up to `cap` queued bytes, oldest first, into `out`: peek, then drop.
 * Returns the count. */
uint32_t vt_ttydev_take(vt_ttydev_t* dev, uint8_t* out, uint32_t cap);

/* Whether the READ `dev` holds can be answered now: it has bytes to take, or
 * its slot hung up and the answer is end of file. */
int vt_ttydev_ready(const vt_ttydev_t* dev);

#endif
