/* vt_slots.h - the vt's slot table.
 *
 * Every slot the vt serves is one vt_slot_t in an idtable (src/shared/idtable.h,
 * docs/architecture/35-kernel-object-tables.md): the table grows on demand, so
 * the number of slots is not a compile-time ceiling.
 *
 * A slot's NUMBER is its idtable id minus one. The number is what the rest of
 * the system names a slot by: process_t.ctty, the console-ring record tag,
 * VT_IPC_* arguments and the spawn-info tty. vt_slots_init allocates the fixed
 * slots first, in order, on an empty table, so they hold numbers 0..fixed-1
 * (vt-0 the GUI slot, vt-1 the system console, the rest plain text slots; see
 * vt_types.h). A slot allocated later takes the next unused number. The id
 * counter is monotonic and wraps only at 2^32 and never hands out a live id,
 * so a freed slot's number does not come back in practice and never while a
 * slot still holds it.
 *
 * Lookup by number walks the table, which is short. A hot path holds the
 * vt_slot_t pointer instead of re-resolving its number. A pointer stays valid
 * until that slot is freed: the table never moves a live element.
 *
 * Every slot has a KIND, fixed at allocation, which decides where it is
 * rendered and what may be done with it (docs/architecture/19-virtual-terminal.md,
 * "Slot kinds"):
 *
 *   GUI     vt-0. The compositor draws the screen while it is visible; no
 *           text, no serial binding, no shell.
 *   TEXT    vt-1..vt-3. Rendered by the vt on the framebuffer while visible,
 *           bindable to serial, given a shell by the vt on first use.
 *   PSEUDO  allocated at run time for a master process that renders the
 *           slot itself. Never visible on the framebuffer, never bound to
 *           serial, and its shell is started by its master, not by the vt.
 *
 * Every slot but the GUI slot has a terminal (wasmos/libterm.h, libterm.wlp)
 * that its output is fed into; its `tty.cells` and cursor fields are what the
 * terminal last drew (vt_slot_sync). A pseudo slot's terminal keeps
 * VT_PTY_HISTORY_LINES lines of scrollback for its master's view.
 *
 * The table holds no lock; the vt is single-threaded.
 */
#ifndef WASMOS_VT_SLOTS_H
#define WASMOS_VT_SLOTS_H

#include <stdint.h>

#include "idtable.h"
#include "vt_ldisc.h"
#include "vt_outmux.h"
#include "vt_types.h"
#include "wasmos/vt_pty.h"

typedef enum {
    VT_SLOT_GUI = 0,
    VT_SLOT_TEXT = 1,
    VT_SLOT_PSEUDO = 2,
} vt_slot_kind_t;

typedef struct {
    idtable_header_t header; /* first member (idtable.h); header.id == number + 1 */
    uint32_t number;
    vt_slot_kind_t kind;
    vt_tty_t tty; /* tty.cells and tty.term are owned by the slot */
    vt_outmux_t outmux;
    /* Endpoint that claimed the reader role with the first VT_IPC_READ_REQ, or
     * -1. For vt-0 it is the compositor's key/visibility sink. */
    int32_t reader_ep;
    /* Endpoint registered with VT_IPC_REGISTER_WRITER, or -1. */
    int32_t writer_ep;
    /* Non-zero once the vt has asked for a shell on this slot. */
    uint8_t cli_spawned;
    /* Pseudo slots only (VT_PTY_ATTACH_REQ): the master's grid buffer, or -1
     * before one is attached; the endpoint that attached it, which receives
     * VT_PTY_DIRTY; the offset of the first cell in it. */
    int32_t pty_grid_buffer;
    int32_t pty_master_ep;
    uint32_t pty_header_size;
    /* The generation of the last VT_PTY_FETCH_REQ (0 before the first). */
    uint32_t pty_generation;
    /* Non-zero while a VT_PTY_DIRTY has been sent and not yet fetched. */
    uint8_t pty_dirty_sent;
    /* Non-zero once output or a locally echoed key has reached the terminal
     * since its last draw (vt_slot_sync clears it). */
    uint8_t dirty;
} vt_slot_t;

typedef struct {
    idtable_t table;
    /* Receives what a slot's terminal answers its program (wasmos/libterm.h,
     * wasmos_term_reply_fn), with the slot's number as `user`; NULL drops the
     * answers. */
    wasmos_term_reply_fn reply;
} vt_slots_t;

/* Every drawn grid is allocated for the maximum geometry: the framebuffer may
 * report its real geometry only after the vt is serving, and vt_slot_regrid
 * then changes only the row stride. */
#define VT_SLOT_CELLS ((uint32_t)VT_MAX_COLS * (uint32_t)VT_MAX_ROWS)

/* Prepare an empty table and allocate the fixed slots 0..fixed_count-1, owned
 * by `owner_context_id`: slot 0 GUI, the rest TEXT. `reply` receives every
 * slot's terminal answers (vt_slots_t.reply). Returns WASMOS_OK, or the status
 * of the allocation that failed (the table is destroyed again then). */
int vt_slots_init(vt_slots_t* slots, uint32_t fixed_count, uint32_t owner_context_id,
                  wasmos_term_reply_fn reply);

/* Free every slot and the table itself. */
void vt_slots_destroy(vt_slots_t* slots);

/* Allocate a slot of `kind` with the next unused number, its tty reset, its
 * grid blank and its geometry VT_COLS_DEFAULT x VT_ROWS_DEFAULT, with a
 * terminal of that geometry unless it is the GUI slot. Returns the slot, or
 * NULL with *out_status set: WASMOS_FULL when the table cannot grow,
 * WASMOS_NOMEM when the grid or the terminal cannot be allocated. */
vt_slot_t* vt_slots_alloc(vt_slots_t* slots, uint32_t owner_context_id, vt_slot_kind_t kind,
                          int* out_status);

/* The live slot with this number, or NULL. */
vt_slot_t* vt_slots_get(vt_slots_t* slots, uint32_t number);

/* The live slot an IPC argument word names, or NULL. The word carries the
 * 32-bit slot number's bits; every value is a candidate and the table alone
 * decides whether it is live. */
vt_slot_t* vt_slots_from_ipc(vt_slots_t* slots, int32_t word);

/* Free one slot and its grid. WASMOS_NOENT if no live slot has that number. */
int vt_slots_free(vt_slots_t* slots, uint32_t number);

/* Walk the live slots in unspecified order (idtable_first / idtable_next); the
 * walk survives vt_slots_free of the slot it just returned. */
vt_slot_t* vt_slots_first(vt_slots_t* slots, list_iter_t* it);
vt_slot_t* vt_slots_next(list_iter_t* it);

/* The slot whose reader or writer is `endpoint`, or NULL. A negative endpoint
 * matches nothing. */
vt_slot_t* vt_slots_find_endpoint(vt_slots_t* slots, int32_t endpoint);

/* ----------------------------------------------------------- pseudo slots
 *
 * A pseudo slot belongs to the master context that opened it (VT_PTY_OPEN_REQ):
 * its header's owner_context_id. Every other VT_PTY_* request names the slot
 * and is served only for that context. Context 0 is never a guest's, so the
 * fixed slots, which the vt creates under its own owner id, are never a
 * master's. docs/architecture/19-virtual-terminal.md, "Pseudo Slots". */

/* Pseudo slots one master holds open at once. A starvation bound, below
 * VT_PTY_SLOTS_MAX: one master must not take every pseudo slot the vt has room
 * for. */
#define VT_PTY_PER_OWNER_MAX 4u

/* Pseudo slots open at once, all masters together: the bound that keeps the
 * vt's memory inside its max_memory (linker.metadata). A pseudo slot at
 * 160x64 with VT_PTY_HISTORY_LINES of scrollback holds about 2.5 MiB --
 * VT_SLOT_CELLS cells of grid (80 KiB), its terminal's two screens (0.5 MiB)
 * and 500 scrollback lines of 160 libtsm cells (1.9 MiB) -- so these take at
 * most about 20 MiB, beside the text slots and the link set. A heap the vt
 * exhausts fails every later allocation, the fixed slots' included. */
#define VT_PTY_SLOTS_MAX 8u

/* What closing a pseudo slot tells the rest of the vt. Either hook may be
 * NULL. */
typedef struct {
    /* Pseudo slot `number` has been freed. */
    void (*closed)(uint32_t number, void* user);
    /* Told, once per distinct endpoint, that the pseudo slot `number` it read
     * from or wrote to has been closed; runs after `closed`. */
    void (*hangup)(int32_t endpoint, uint32_t number, void* user);
    void* user;
} vt_slot_close_ops_t;

/* Open a pseudo slot owned by `owner_context_id`, at the default geometry and
 * with no reader or writer. Returns it, or NULL with *out_status set to
 * WASMOS_ERR_VT_PTY_NO_SLOT for context 0, an owner already holding
 * VT_PTY_PER_OWNER_MAX pseudo slots, VT_PTY_SLOTS_MAX pseudo slots open in
 * all, or a table or heap that cannot grow. */
vt_slot_t* vt_slots_open_pseudo(vt_slots_t* slots, uint32_t owner_context_id, int* out_status);

/* The pseudo slot a VT_PTY_* request names by its IPC word, when
 * `requester_context_id` owns it. Otherwise NULL with *out_status set to
 * WASMOS_ERR_VT_BAD_TTY_ID (no such slot), WASMOS_ERR_VT_PTY_NOT_PSEUDO (a
 * fixed slot) or WASMOS_ERR_VT_PTY_NOT_OWNER (another context's, or context
 * 0). */
vt_slot_t* vt_slots_pty_lookup(vt_slots_t* slots, int32_t word, uint32_t requester_context_id,
                               int* out_status);

/* Free pseudo slot `slot`, report it through `ops->closed`, then hang up its
 * reader and its writer through `ops->hangup`, each distinct endpoint once,
 * reader first. The slot is gone before either hook runs, so a read a hangup
 * provokes finds no slot. Its number is never handed out again
 * (vt_slots_alloc). `ops` may be NULL. */
void vt_slots_close_pseudo(vt_slots_t* slots, vt_slot_t* slot, const vt_slot_close_ops_t* ops);

/* Close every pseudo slot `owner_context_id` owns, as vt_slots_close_pseudo
 * does, and return how many. A fixed slot is never closed. Idempotent: the
 * hangup for an ended context may arrive more than once (doc 09, "Peer
 * Hangup"). */
uint32_t vt_slots_release_owner(vt_slots_t* slots, uint32_t owner_context_id,
                                const vt_slot_close_ops_t* ops);

/* What the vt knows of a requester's controlling slot (process_t.ctty, which
 * the kernel sets at spawn): `known` is 0 when it could not be learned. */
typedef struct {
    uint8_t known;
    uint32_t ctty;
} vt_peer_t;

/* Make `endpoint` the slot's reader (VT_IPC_READ_REQ). Returns WASMOS_OK when
 * it is or becomes the reader, WASMOS_ERR_VT_READER_BUSY when another endpoint
 * is. A pseudo slot's reader must be a process the slot controls, since it
 * takes the master's input: else WASMOS_ERR_VT_PTY_NOT_CTTY. `peer` describes
 * the requester and is consulted only for a pseudo slot's new reader. */
int vt_slot_claim_reader(vt_slot_t* slot, int32_t endpoint, const vt_peer_t* peer);

/* Make `endpoint` the slot's writer (VT_IPC_REGISTER_WRITER), replacing an
 * earlier one, whose process may have ended without unregistering. A pseudo
 * slot's writer, which may also set its input mode and attributes, must be a
 * process the slot controls: else WASMOS_ERR_VT_PTY_NOT_CTTY and the writer
 * is unchanged. Returns WASMOS_OK otherwise. */
int vt_slot_register_writer(vt_slot_t* slot, int32_t endpoint, const vt_peer_t* peer);

/* Whether the vt must learn the requester's controlling slot before
 * `endpoint` may become `slot`'s reader or writer: only for a pseudo slot,
 * and for the reader only while `endpoint` is not already it. */
int vt_slot_needs_peer(const vt_slot_t* slot, int32_t endpoint, int for_reader);

/* Check a VT_PTY_INPUT_REQ descriptor: the vt_pty_input_t at `offset` of the
 * master's buffer plus the `len` bytes after it must lie within the `size` the
 * request was sent with, and offset + size must fit an int32 (the buffer
 * calls' offsets). With `hdr` NULL only offset and size are checked, before
 * the header is read. Returns WASMOS_OK or WASMOS_ERR_VT_PTY_BAD_INPUT. */
int vt_pty_input_check(int32_t offset, int32_t size, const vt_pty_input_t* hdr);

/* Feed `len` input bytes to `slot` through the line discipline, exactly as
 * serial input for a text slot goes (vt_ldisc_input). */
void vt_slot_input(const vt_ldisc_t* ld, vt_slot_t* slot, const uint8_t* bytes, uint32_t len);

/* Check a grid buffer's header (vt_pty.h) as the master wrote it: magic,
 * version, a header_size that holds the header, and 1..VT_MAX_COLS by
 * 1..VT_MAX_ROWS cells. On WASMOS_OK *out_bytes is the extent the grid needs,
 * header_size + cols * rows cells, which fits an int32 (the buffer calls'
 * offsets). Otherwise WASMOS_ERR_VT_PTY_BAD_GRID. */
int vt_pty_grid_check(const vt_pty_grid_header_t* hdr, uint32_t* out_bytes);

/* Attach grid buffer `buffer` with header `hdr` to pseudo slot `slot`, for the
 * master endpoint `master_ep`: re-lay the slot to the header's geometry
 * (vt_slot_regrid) and record the buffer, replacing an earlier one. A new
 * DIRTY edge starts, since the master fetches after the reply. Returns
 * WASMOS_OK, or WASMOS_ERR_VT_PTY_BAD_GRID with the slot unchanged. The caller
 * has checked that the buffer is as large as vt_pty_grid_check says. */
int vt_slot_pty_attach(vt_slot_t* slot, int32_t buffer, int32_t master_ep,
                       const vt_pty_grid_header_t* hdr);

/* The slot's grid changed. Returns 1 when a VT_PTY_DIRTY is to be sent now --
 * the slot has a grid and none is outstanding -- and records it as sent;
 * otherwise 0. */
int vt_slot_pty_touch(vt_slot_t* slot);

/* The DIRTY vt_slot_pty_touch asked for could not be sent: the next change
 * asks again. */
void vt_slot_pty_dirty_lost(vt_slot_t* slot);

/* A VT_PTY_FETCH_REQ copies the grid now: advance and return the generation,
 * and let the next change raise a DIRTY again. */
uint32_t vt_slot_pty_fetched(vt_slot_t* slot);

/* Fill the fields the vt owns in a grid header -- cursor position, flags and
 * the current generation -- leaving the master's fields alone. */
void vt_slot_pty_fill_header(const vt_slot_t* slot, vt_pty_grid_header_t* hdr);

/* The vt's access to a master's transfer buffers, as a grantee
 * (docs/architecture/12-dma-transfers.md). `read` and `write` return 0 or a
 * negative code, and `offset` is a byte offset into the buffer. `lent_by`
 * answers whether the vt's grant on `buffer` was lent by `lender_context` with
 * at least `rights` (WASMOS_BUFFER_GRANT_READ / WRITE): 0, or a negative code
 * (xfer_buffer_lent_by). */
typedef struct {
    int (*read)(void* user, int32_t buffer, void* dst, uint32_t len, int32_t offset);
    int (*write)(void* user, int32_t buffer, const void* src, uint32_t len, int32_t offset);
    int (*lent_by)(void* user, int32_t buffer, uint32_t lender_context, uint32_t rights);
    void* user;
} vt_pty_xfer_t;

/* Bytes one VT_PTY_INPUT_REQ feeds at most: one input queue's worth
 * (vt_tty_t.input_q), so a master cannot hold the vt, which serves every slot,
 * in one request. The reply says how many were taken. */
#define VT_PTY_INPUT_MAX 256u

/* Serve VT_PTY_INPUT_REQ for `requester_context_id`: the vt_pty_input_t at
 * `offset` of `buffer`, sent with `size`, names the slot, and only its owner
 * may type into it, from a buffer it lent the vt READ (else
 * WASMOS_ERR_VT_PTY_NOT_LENT). Its bytes go through the slot's line discipline as serial
 * input does, at most VT_PTY_INPUT_MAX of them, all or none: the bytes are
 * read whole before any is fed, so a refused request typed nothing. Returns WASMOS_OK with
 * *out_taken bytes fed, or the vt code to answer with. */
int vt_slots_pty_input(vt_slots_t* slots, const vt_ldisc_t* ld, const vt_pty_xfer_t* xfer,
                       uint32_t requester_context_id, int32_t buffer, int32_t offset, int32_t size,
                       uint32_t* out_taken);

/* Serve VT_PTY_ATTACH_REQ for `requester_context_id`: read the header the
 * master wrote at the start of `buffer`, check that the buffer reaches as far
 * as the grid needs (by reading its last byte), and attach it to the slot
 * `slot_word` names (vt_slot_pty_attach), with `master_ep` receiving its
 * VT_PTY_DIRTY. The requester must have lent the buffer READ|WRITE, since
 * fetches write it; otherwise WASMOS_ERR_VT_PTY_NOT_LENT and the slot keeps
 * its grid. Returns WASMOS_OK or the vt code to answer with. */
int vt_slots_pty_attach(vt_slots_t* slots, const vt_pty_xfer_t* xfer, uint32_t requester_context_id,
                        int32_t slot_word, int32_t buffer, int32_t master_ep);

/* Serve VT_PTY_FETCH_REQ for `requester_context_id`: copy the slot's view,
 * cursor and next generation into its attached grid buffer; the master reads
 * it only after the reply, so the two never touch it at once. The grant
 * must still be the requester's, with WRITE (else WASMOS_ERR_VT_PTY_NOT_LENT).
 *
 * `view` is how many lines back from the live screen the view starts, capped
 * at the lines the slot's terminal holds in its scrollback: the top `view`
 * rows are scrollback lines, oldest first, each cut or blank-padded to the
 * slot's width, and the live screen's top rows follow (wasmos_term_draw, which
 * leaves the view in tty.cells). The cursor moves down with the screen and is
 * hidden once it falls below the view. Returns WASMOS_OK with
 * *out_generation and *out_view (the view applied) set, or the vt code to
 * answer with. */
int vt_slots_pty_fetch(vt_slots_t* slots, const vt_pty_xfer_t* xfer, uint32_t requester_context_id,
                       int32_t slot_word, uint32_t view, uint32_t* out_generation,
                       uint32_t* out_view);

/* Reset a slot's tty to its initial state (cooked mode off, empty queues, the
 * terminal hard-reset: default colours and modes, empty screen and scrollback,
 * cursor home and visible) and draw its blank grid, keeping the allocations,
 * the geometry, the slot number and the reader/writer registration. */
void vt_slot_reset(vt_slot_t* slot);

/* Send a key the slot's terminal encodes (wasmos_term_key): the bytes go to
 * the slot's reply hook, and, when the program turned local echo on
 * (WASMOS_TERM_MODE_LOCAL_ECHO), through its screen as well, and only then is
 * the slot marked `dirty`. */
void vt_slot_key(vt_slot_t* slot, uint32_t key, uint32_t mods);

/* Draw the slot's live screen into tty.cells and its cursor into the tty's
 * cursor fields, and clear `dirty`. A slot without a terminal keeps its grid. */
void vt_slot_sync(vt_slot_t* slot);

/* Whether `slot` may become the visible slot (VT_IPC_SWITCH_TTY, the
 * Ctrl+Shift+Fn hotkeys): WASMOS_OK for GUI and TEXT,
 * WASMOS_ERR_VT_SWITCH_SLOT_PSEUDO for a pseudo slot. */
int vt_slot_may_show(const vt_slot_t* slot);

/* Whether `slot` may be bound to the serial console (VT_IPC_BIND_SERIAL_REQ):
 * WASMOS_OK for TEXT, WASMOS_ERR_VT_SERIAL_SLOT_GUI for the GUI slot,
 * WASMOS_ERR_VT_SERIAL_SLOT_PSEUDO for a pseudo slot. */
int vt_slot_may_bind_serial(const vt_slot_t* slot);

/* Give one slot the geometry `cols` x `rows`: its terminal is resized
 * (wasmos_term_resize: a screen that loses rows keeps them down to the
 * cursor's, scrolling the top ones off only as far as the cursor's row needs;
 * columns are cut or padded on the right) and drawn into
 * the grid, whose VT_SLOT_CELLS capacity holds any geometry, so only its row
 * stride changes. A slot without a terminal gets a blank grid. Returns
 * WASMOS_OK; WASMOS_INVAL for a dimension of 0 or beyond VT_MAX_COLS /
 * VT_MAX_ROWS, or WASMOS_NOMEM when the terminal could not grow: the slot
 * keeps its geometry then, and its grid shows the terminal as the failed
 * resize left it (wasmos_term_resize). */
int vt_slot_regrid(vt_slot_t* slot, uint16_t cols, uint16_t rows);

/* Whether `slot` takes the framebuffer's geometry when it changes: the slots
 * the vt renders there (GUI and TEXT). A pseudo slot keeps its master's. */
int vt_slot_follows_framebuffer(const vt_slot_t* slot);

/* Re-lay every slot that follows the framebuffer out for its new text geometry
 * (vt_slot_regrid). Returns WASMOS_OK, or WASMOS_INVAL for a geometry
 * vt_slot_regrid refuses, in which case no slot changes. */
int vt_slots_follow_framebuffer(vt_slots_t* slots, uint16_t cols, uint16_t rows);

/* Whether the vt should start a shell on `slot` itself: only a TEXT slot that
 * has no registered writer and for which the vt has not asked already. */
int vt_slot_wants_lazy_cli(const vt_slot_t* slot);

#endif
