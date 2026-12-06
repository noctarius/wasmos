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
 * The table holds no lock; the vt is single-threaded.
 */
#ifndef WASMOS_VT_SLOTS_H
#define WASMOS_VT_SLOTS_H

#include <stdint.h>

#include "idtable.h"
#include "vt_outmux.h"
#include "vt_types.h"

typedef enum {
    VT_SLOT_GUI = 0,
    VT_SLOT_TEXT = 1,
    VT_SLOT_PSEUDO = 2,
} vt_slot_kind_t;

typedef struct {
    idtable_header_t header; /* first member (idtable.h); header.id == number + 1 */
    uint32_t number;
    vt_slot_kind_t kind;
    vt_tty_t tty; /* tty.cells is owned by the slot, VT_SLOT_CELLS cells */
    vt_outmux_t outmux;
    /* Endpoint that claimed the reader role with the first VT_IPC_READ_REQ, or
     * -1. For vt-0 it is the compositor's key/visibility sink. */
    int32_t reader_ep;
    /* Endpoint registered with VT_IPC_REGISTER_WRITER, or -1. */
    int32_t writer_ep;
    /* Non-zero once the vt has asked for a shell on this slot. */
    uint8_t cli_spawned;
} vt_slot_t;

typedef struct {
    idtable_t table;
} vt_slots_t;

/* Every grid is allocated for the maximum geometry: the framebuffer may report
 * its real geometry only after the vt is serving, and vt_regrid then changes
 * only the row stride. */
#define VT_SLOT_CELLS ((uint32_t)VT_MAX_COLS * (uint32_t)VT_MAX_ROWS)

/* Prepare an empty table and allocate the fixed slots 0..fixed_count-1, owned
 * by `owner_context_id`: slot 0 GUI, the rest TEXT. Returns WASMOS_OK, or the
 * status of the allocation that failed (the table is destroyed again then). */
int vt_slots_init(vt_slots_t* slots, uint32_t fixed_count, uint32_t owner_context_id);

/* Free every slot and the table itself. */
void vt_slots_destroy(vt_slots_t* slots);

/* Allocate a slot of `kind` with the next unused number, its tty reset, its
 * grid blank and its geometry VT_COLS_DEFAULT x VT_ROWS_DEFAULT. Returns the slot, or NULL with
 * *out_status set: WASMOS_FULL when the table cannot grow, WASMOS_NOMEM when the grid cannot be
 * allocated. */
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

/* Reset a slot's tty to its initial state (white on black, cursor visible,
 * cooked mode off, empty queues and history) and blank its grid, keeping the
 * grid allocation, the geometry, the slot number and the reader/writer
 * registration. */
void vt_slot_reset(vt_slot_t* slot);

/* Whether `slot` may become the visible slot (VT_IPC_SWITCH_TTY, the
 * Ctrl+Shift+Fn hotkeys): WASMOS_OK for GUI and TEXT,
 * WASMOS_ERR_VT_SWITCH_SLOT_PSEUDO for a pseudo slot. */
int vt_slot_may_show(const vt_slot_t* slot);

/* Whether `slot` may be bound to the serial console (VT_IPC_BIND_SERIAL_REQ):
 * WASMOS_OK for TEXT, WASMOS_ERR_VT_SERIAL_SLOT_GUI for the GUI slot,
 * WASMOS_ERR_VT_SERIAL_SLOT_PSEUDO for a pseudo slot. */
int vt_slot_may_bind_serial(const vt_slot_t* slot);

/* Re-lay one slot's grid out for `cols` x `rows`, in place. The grid has
 * VT_SLOT_CELLS capacity, so only the row stride changes: the top-left
 * min(rows) x min(cols) is kept, the rest is blank, the cursor is clamped and
 * a saved cursor is dropped. Returns WASMOS_OK, or WASMOS_INVAL for a
 * dimension of 0 or beyond VT_MAX_COLS / VT_MAX_ROWS (the slot is unchanged
 * then). */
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
