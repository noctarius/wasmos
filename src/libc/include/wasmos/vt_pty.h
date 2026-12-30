/* vt_pty.h - buffer layouts of the vt's pseudo-slot master protocol.
 *
 * A pseudo slot is a vt slot whose screen is a master process (a terminal
 * window, later a remote shell) instead of the framebuffer or serial. The vt
 * keeps the slot's line discipline and passes its output on as bytes,
 * unparsed; the master runs the terminal emulator (wasmos/libterm.h) and
 * renders it. The VT_PTY_* opcodes are in abi/opcodes.yaml, the codes they
 * fail with are the vt domain's PTY_* codes in abi/errors.yaml, and the
 * design is docs/architecture/19-virtual-terminal.md, "Pseudo Slots".
 *
 * Every buffer below belongs to the MASTER: it is the client of every
 * VT_PTY_* exchange, so it acquires them, lends them to the vt and releases
 * them (docs/architecture/12-dma-transfers.md). All fields are little-endian
 * and naturally aligned.
 *
 * Request descriptors (VT_PTY_INPUT_REQ, VT_PTY_STREAM_REQ,
 * VT_PTY_WINSIZE_REQ): arg0=buffer_id, arg1=byte offset, arg2=size, in a
 * buffer lent to the vt READ. The vt reads a descriptor before it replies,
 * so the master may rewrite it once the reply has arrived.
 *
 *   Input (VT_PTY_INPUT_REQ):
 *
 *     vt_pty_input_t                        at the request's offset
 *     uint8_t bytes[len]                    right after it
 *
 *   The bytes enter the slot's line discipline exactly as serial input does.
 *   The vt may take fewer than `len` in one request; the reply's arg0 says
 *   how many, and the master sends the rest in a later request. A request
 *   that fails fed none of its bytes.
 *
 *   Stream (VT_PTY_STREAM_REQ): a vt_pty_stream_t naming the slot, the ring
 *   buffer and the master's doorbell.
 *
 *   Window size (VT_PTY_WINSIZE_REQ): a vt_pty_winsize_t.
 *
 * Ring buffer (VT_PTY_STREAM_REQ, lent READ|WRITE for the life of the slot):
 * a wasmos_ringbuf (wasmos/ringbuf.h) of `ring_bytes` region bytes, header
 * included, that the master initialised (wasmos_ringbuf_init) before the
 * request and consumes. The vt maps it and is its only producer. Its bytes
 * are the slot's output as a program wrote it, with "\n" turned into "\r\n"
 * (ONLCR) and the vt's echo of typed input mixed in where it happened. The
 * vt rings the stream's doorbell after every batch it writes; the master
 * drains the ring to empty on every ring of it. When the ring is full the vt
 * keeps what does not fit, up to VT_PTY_BACKLOG_MAX bytes per slot, and arms
 * the ring's space wait (wasmos_ringbuf_arm_space); a master that finds the
 * wait armed after a drain (wasmos_ringbuf_space_waiter) rings the vt's
 * notification endpoint, the VT_PTY_STREAM_REQ reply's arg0. Output past the
 * backlog is dropped: the vt raises WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED and
 * writes a line naming the bytes lost once the ring has room. */
#ifndef WASMOS_LIBC_WASMOS_VT_PTY_H
#define WASMOS_LIBC_WASMOS_VT_PTY_H

#include <stdint.h>

/* The largest window size VT_PTY_WINSIZE_REQ takes; libterm's ceiling
 * (wasmos/libterm.h, WASMOS_TERM_MAX_COLS x WASMOS_TERM_MAX_ROWS). */
#define VT_PTY_MAX_COLS 1024u
#define VT_PTY_MAX_ROWS 1024u

/* The ring region sizes VT_PTY_STREAM_REQ takes, header included: the vt maps
 * the region into its own memory for the life of the slot. */
#define VT_PTY_RING_MIN_BYTES 1024u
#define VT_PTY_RING_MAX_BYTES (1024u * 1024u)

/* The page a transfer buffer's size is rounded up to at acquire
 * (docs/architecture/12-dma-transfers.md). The vt maps a ring's whole buffer,
 * so the buffer VT_PTY_STREAM_REQ names holds ring_bytes rounded up to this
 * and no more: a buffer acquired for the ring alone. */
#define VT_PTY_PAGE_BYTES 4096u

/* Output the vt keeps for one slot while its ring is full, beyond which it
 * drops output (see the ring buffer above). */
#define VT_PTY_BACKLOG_MAX (256u * 1024u)

#define VT_PTY_STREAM_VERSION 1u

typedef struct {
    uint32_t slot; /* the pseudo slot the bytes are for */
    uint32_t len;  /* bytes that follow this header */
} vt_pty_input_t;

_Static_assert(sizeof(vt_pty_input_t) == 8u, "vt_pty_input_t is a wire layout");

typedef struct {
    uint32_t version;    /* VT_PTY_STREAM_VERSION */
    uint32_t slot;       /* the pseudo slot whose output the ring carries */
    int32_t ring_buffer; /* the ring's transfer buffer, lent READ|WRITE */
    uint32_t ring_bytes; /* the ring's region bytes, header included; the
                          * buffer holds at least this many */
    int32_t doorbell;    /* the master's notification endpoint, granted to
                          * the vt (ipc_notify_grant) */
} vt_pty_stream_t;

_Static_assert(sizeof(vt_pty_stream_t) == 20u, "vt_pty_stream_t is a wire layout");

typedef struct {
    uint32_t slot;
    uint16_t cols; /* 1..VT_PTY_MAX_COLS */
    uint16_t rows; /* 1..VT_PTY_MAX_ROWS */
} vt_pty_winsize_t;

_Static_assert(sizeof(vt_pty_winsize_t) == 8u, "vt_pty_winsize_t is a wire layout");

#endif
