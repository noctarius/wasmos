/* vt_pty.h - buffer layouts of the vt's pseudo-slot master protocol.
 *
 * A pseudo slot is a vt slot whose screen is a master process (a terminal
 * window, later a remote shell) instead of the framebuffer or serial; the vt
 * keeps the slot's emulation and the master renders it.  The VT_PTY_* opcodes
 * are in abi/opcodes.yaml, the codes they fail with are the vt domain's
 * PTY_* codes in abi/errors.yaml, and the design is
 * docs/architecture/19-virtual-terminal.md, "Pseudo Slots".
 *
 * Both buffers below belong to the MASTER: it is the client of every VT_PTY_*
 * exchange, so it acquires them, lends them to the vt and releases them
 * (docs/architecture/12-dma-transfers.md).  The vt reads and writes them by
 * buffer id as a grantee and never maps them.  All fields are little-endian
 * and naturally aligned.
 *
 * Grid buffer (VT_PTY_ATTACH_REQ, lent READ|WRITE: the vt reads the header
 * and checks the buffer's extent at attach, and writes at fetch):
 *
 *     vt_pty_grid_header_t                  at offset 0
 *     vt_pty_cell_t[cols * rows]            at offset header_size
 *
 * The master fills magic, version, header_size, cols and rows before it
 * attaches; the vt re-lays the slot to that geometry and from then on writes
 * only the cursor fields, flags, generation and the cells, during a
 * VT_PTY_FETCH_REQ and never between one.  The master reads the buffer only
 * after the FETCH reply, so the two never touch it at the same time.  To
 * resize, the master attaches a new buffer and releases the old one after the
 * reply; an attached buffer is never resized in place.
 *
 * Input buffer (VT_PTY_INPUT_REQ, lent READ):
 *
 *     vt_pty_input_t                        at the request's offset
 *     uint8_t bytes[len]                    right after it
 *
 * The bytes enter the slot's line discipline exactly as serial input does.
 * The vt may take fewer than `len` in one request; the reply's arg0 says how
 * many, and the master sends the rest in a later request. A request that
 * fails fed none of its bytes. */
#ifndef WASMOS_LIBC_WASMOS_VT_PTY_H
#define WASMOS_LIBC_WASMOS_VT_PTY_H

#include <stdint.h>

#define VT_PTY_GRID_MAGIC 0x59545056u /* "VPTY" */
#define VT_PTY_GRID_VERSION 1u

/* vt_pty_grid_header_t.flags */
#define VT_PTY_GRID_CURSOR_VISIBLE 0x1u

/* The largest grid the vt lays a slot out to; VT_PTY_ATTACH_REQ refuses a
 * header past either with WASMOS_ERR_VT_PTY_BAD_GRID. */
#define VT_PTY_MAX_COLS 160u
#define VT_PTY_MAX_ROWS 64u

typedef struct {
    /* Written by the master before VT_PTY_ATTACH_REQ. */
    uint32_t magic;       /* VT_PTY_GRID_MAGIC */
    uint32_t version;     /* VT_PTY_GRID_VERSION */
    uint32_t header_size; /* bytes before the first cell; >= sizeof(this) */
    uint16_t cols;        /* 1..VT_PTY_MAX_COLS */
    uint16_t rows;        /* 1..VT_PTY_MAX_ROWS */
    /* Written by the vt during VT_PTY_FETCH_REQ. */
    uint16_t cursor_col;
    uint16_t cursor_row;
    uint32_t flags;      /* VT_PTY_GRID_* */
    uint32_t generation; /* increases with every fetch; the FETCH reply carries it */
} vt_pty_grid_header_t;

_Static_assert(sizeof(vt_pty_grid_header_t) == 28u, "vt_pty_grid_header_t is a wire layout");

/* One cell: the layout of the vt's own cells (vt_cell_t) and of the
 * framebuffer blit grid (fbtext_blit_cell_t), so the vt copies its grid
 * without conversion. */
typedef struct {
    uint32_t ch;  /* Unicode codepoint; 0 = blank */
    uint8_t fg;   /* 4-bit palette index */
    uint8_t bg;   /* 4-bit palette index */
    uint8_t attr; /* bit 0 = bold */
    uint8_t _pad;
} vt_pty_cell_t;

_Static_assert(sizeof(vt_pty_cell_t) == 8u, "vt_pty_cell_t is a wire layout");

typedef struct {
    uint32_t slot; /* the pseudo slot the bytes are for */
    uint32_t len;  /* bytes that follow this header */
} vt_pty_input_t;

_Static_assert(sizeof(vt_pty_input_t) == 8u, "vt_pty_input_t is a wire layout");

#endif
