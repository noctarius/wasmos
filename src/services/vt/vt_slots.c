/* vt_slots.c - the vt's slot table (vt_slots.h). */
#include "vt_slots.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"

/* Slots per backing chunk: the fixed slots fit in one, and a pseudo slot is
 * rare enough that a small chunk wastes nothing. */
#define VT_SLOTS_CHUNK 4u

/* A cell of a grid nothing has drawn: empty, in the default colours. */
static const vt_cell_t g_blank_cell = {
    .ch = 0u, .fg = WASMOS_TERM_DEFAULT_FG, .bg = WASMOS_TERM_DEFAULT_BG, .attr = 0u, .pad = 0u};

static void vt_cells_blank(vt_cell_t* cells, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        cells[i] = g_blank_cell;
    }
}

void vt_slot_sync(vt_slot_t* slot) {
    slot->dirty = 0;
    if (!slot->tty.term || !slot->tty.cells) {
        return;
    }
    wasmos_term_cursor_t cursor;
    (void)wasmos_term_draw(slot->tty.term, 0u, slot->tty.cells, &cursor);
    slot->tty.cursor_col = cursor.col;
    slot->tty.cursor_row = cursor.row;
    slot->tty.cursor_visible = cursor.visible;
}

void vt_slot_reset(vt_slot_t* slot) {
    vt_cell_t* cells = slot->tty.cells;
    wasmos_term_t* term = slot->tty.term;
    uint16_t cols = slot->tty.cols;
    uint16_t rows = slot->tty.rows;
    memset(&slot->tty, 0, sizeof(slot->tty));
    slot->tty.slot = slot->number;
    slot->tty.cols = cols;
    slot->tty.rows = rows;
    slot->tty.cells = cells;
    slot->tty.term = term;
    slot->tty.cursor_visible = 1;
    slot->tty.input_history_nav = -1;
    vt_outmux_init(&slot->outmux);
    wasmos_term_reset(term);
    if (cells) {
        vt_cells_blank(cells, VT_SLOT_CELLS);
    }
    vt_slot_sync(slot);
}

vt_slot_t* vt_slots_alloc(vt_slots_t* slots, uint32_t owner_context_id, vt_slot_kind_t kind,
                          int* out_status) {
    int status = WASMOS_OK;
    vt_slot_t* slot = (vt_slot_t*)idtable_alloc(&slots->table, owner_context_id, &status);
    if (!slot) {
        if (out_status) {
            *out_status = status;
        }
        return NULL;
    }
    slot->number = slot->header.id - 1u;
    vt_cell_t* cells = (vt_cell_t*)malloc(VT_SLOT_CELLS * (uint32_t)sizeof(vt_cell_t));
    wasmos_term_t* term = NULL;
    /* A text slot's terminal is opened at the largest grid the framebuffer can
     * give it and then set to the default one: libtsm keeps a line's cells and
     * the lines themselves when its screen shrinks (tsm_screen_resize only
     * grows them), so the regrid that follows the framebuffer
     * (vt_slots_follow_framebuffer) allocates nothing. Every text slot is
     * re-laid out in that one step, as a display comes up, while the vt's queue
     * fills with console-ring doorbells; first-touching fresh linear memory
     * under WARP costs about a millisecond per page, and allocating the grids
     * there stalls the vt long enough to refuse a peer's message. A pseudo slot
     * takes its master's geometry once, at attach, and is opened at the
     * default. The terminal's answers name the slot by number, which stays
     * valid for the slot's life and is never handed out again. */
    uint16_t open_cols = kind == VT_SLOT_TEXT ? (uint16_t)VT_MAX_COLS : (uint16_t)VT_COLS_DEFAULT;
    uint16_t open_rows = kind == VT_SLOT_TEXT ? (uint16_t)VT_MAX_ROWS : (uint16_t)VT_ROWS_DEFAULT;
    if (cells && kind != VT_SLOT_GUI &&
        (wasmos_term_open(&term,
                          open_cols,
                          open_rows,
                          kind == VT_SLOT_PSEUDO ? VT_PTY_HISTORY_LINES : 0u,
                          slots->reply,
                          (void*)(uintptr_t)slot->number) != WASMOS_OK ||
         wasmos_term_resize(term, VT_COLS_DEFAULT, VT_ROWS_DEFAULT) != WASMOS_OK)) {
        if (term) {
            wasmos_term_close(term);
            term = NULL;
        }
        free(cells);
        cells = NULL;
    }
    if (!cells) {
        (void)idtable_free(&slots->table, slot->header.id);
        if (out_status) {
            *out_status = WASMOS_NOMEM;
        }
        return NULL;
    }
    slot->kind = kind;
    slot->tty.cells = cells;
    slot->tty.term = term;
    slot->tty.cols = VT_COLS_DEFAULT;
    slot->tty.rows = VT_ROWS_DEFAULT;
    slot->reader_ep = -1;
    slot->writer_ep = -1;
    slot->cli_spawned = 0;
    slot->pty_grid_buffer = -1;
    slot->pty_master_ep = -1;
    vt_slot_reset(slot);
    if (out_status) {
        *out_status = WASMOS_OK;
    }
    return slot;
}

int vt_slots_init(vt_slots_t* slots, uint32_t fixed_count, uint32_t owner_context_id,
                  wasmos_term_reply_fn reply) {
    slots->reply = reply;
    /* No per-owner quota: the fixed slots belong to the vt for its lifetime. */
    int status = idtable_init(&slots->table, (uint32_t)sizeof(vt_slot_t), VT_SLOTS_CHUNK, 0u);
    if (status != WASMOS_OK) {
        return status;
    }
    for (uint32_t i = 0; i < fixed_count; ++i) {
        vt_slot_kind_t kind = i == 0 ? VT_SLOT_GUI : VT_SLOT_TEXT;
        vt_slot_t* slot = vt_slots_alloc(slots, owner_context_id, kind, &status);
        if (!slot) {
            vt_slots_destroy(slots);
            return status;
        }
        /* An empty table hands out ids from 1 in order; anything else breaks
         * the fixed numbering every peer relies on. */
        if (slot->number != i) {
            vt_slots_destroy(slots);
            return WASMOS_INVAL;
        }
    }
    return WASMOS_OK;
}

void vt_slots_destroy(vt_slots_t* slots) {
    list_iter_t it;
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        free(slot->tty.cells);
        slot->tty.cells = NULL;
        wasmos_term_close(slot->tty.term);
        slot->tty.term = NULL;
    }
    idtable_destroy(&slots->table);
}

vt_slot_t* vt_slots_get(vt_slots_t* slots, uint32_t number) {
    /* number + 1 wraps to 0 for UINT32_MAX, which is never a live id. */
    return (vt_slot_t*)idtable_get(&slots->table, number + 1u);
}

vt_slot_t* vt_slots_from_ipc(vt_slots_t* slots, int32_t word) {
    return vt_slots_get(slots, (uint32_t)word);
}

int vt_slots_free(vt_slots_t* slots, uint32_t number) {
    vt_slot_t* slot = vt_slots_get(slots, number);
    if (!slot) {
        return WASMOS_NOENT;
    }
    free(slot->tty.cells);
    slot->tty.cells = NULL;
    wasmos_term_close(slot->tty.term);
    slot->tty.term = NULL;
    return idtable_free(&slots->table, slot->header.id);
}

vt_slot_t* vt_slots_first(vt_slots_t* slots, list_iter_t* it) {
    return (vt_slot_t*)idtable_first(&slots->table, it);
}

vt_slot_t* vt_slots_next(list_iter_t* it) {
    return (vt_slot_t*)idtable_next(it);
}

vt_slot_t* vt_slots_find_endpoint(vt_slots_t* slots, int32_t endpoint) {
    if (endpoint < 0) {
        return NULL;
    }
    list_iter_t it;
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        if (slot->writer_ep == endpoint || slot->reader_ep == endpoint) {
            return slot;
        }
    }
    return NULL;
}

int vt_slot_may_show(const vt_slot_t* slot) {
    return slot->kind == VT_SLOT_PSEUDO ? WASMOS_ERR_VT_SWITCH_SLOT_PSEUDO : WASMOS_OK;
}

int vt_slot_may_bind_serial(const vt_slot_t* slot) {
    switch (slot->kind) {
    case VT_SLOT_TEXT:
        return WASMOS_OK;
    case VT_SLOT_GUI:
        return WASMOS_ERR_VT_SERIAL_SLOT_GUI;
    case VT_SLOT_PSEUDO:
        return WASMOS_ERR_VT_SERIAL_SLOT_PSEUDO;
    }
    return WASMOS_ERR_VT_BAD_TTY_ID;
}

int vt_slot_wants_lazy_cli(const vt_slot_t* slot) {
    return slot->kind == VT_SLOT_TEXT && !slot->cli_spawned && slot->writer_ep < 0;
}

int vt_slot_regrid(vt_slot_t* slot, uint16_t cols, uint16_t rows) {
    if (cols == 0u || rows == 0u || cols > VT_MAX_COLS || rows > VT_MAX_ROWS) {
        return WASMOS_INVAL;
    }
    vt_tty_t* tty = &slot->tty;
    if (cols == tty->cols && rows == tty->rows) {
        return WASMOS_OK;
    }
    if (tty->term && wasmos_term_resize(tty->term, cols, rows) != WASMOS_OK) {
        return WASMOS_NOMEM;
    }
    tty->cols = cols;
    tty->rows = rows;
    if (tty->term) {
        vt_slot_sync(slot);
        return WASMOS_OK;
    }
    if (tty->cells) {
        vt_cells_blank(tty->cells, (uint32_t)cols * rows);
    }
    tty->cursor_col = 0;
    tty->cursor_row = 0;
    return WASMOS_OK;
}

int vt_slot_follows_framebuffer(const vt_slot_t* slot) {
    return slot->kind != VT_SLOT_PSEUDO;
}

int vt_slots_follow_framebuffer(vt_slots_t* slots, uint16_t cols, uint16_t rows) {
    if (cols == 0u || rows == 0u || cols > VT_MAX_COLS || rows > VT_MAX_ROWS) {
        return WASMOS_INVAL;
    }
    list_iter_t it;
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        if (vt_slot_follows_framebuffer(slot)) {
            (void)vt_slot_regrid(slot, cols, rows);
        }
    }
    return WASMOS_OK;
}

vt_slot_t* vt_slots_open_pseudo(vt_slots_t* slots, uint32_t owner_context_id, int* out_status) {
    uint32_t held = 0;
    list_iter_t it;
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        if (slot->kind == VT_SLOT_PSEUDO && slot->header.owner_context_id == owner_context_id) {
            held++;
        }
    }
    vt_slot_t* slot = NULL;
    if (owner_context_id != 0u && held < VT_PTY_PER_OWNER_MAX) {
        slot = vt_slots_alloc(slots, owner_context_id, VT_SLOT_PSEUDO, NULL);
    }
    if (out_status) {
        *out_status = slot ? WASMOS_OK : WASMOS_ERR_VT_PTY_NO_SLOT;
    }
    return slot;
}

vt_slot_t* vt_slots_pty_lookup(vt_slots_t* slots, int32_t word, uint32_t requester_context_id,
                               int* out_status) {
    int status = WASMOS_OK;
    vt_slot_t* slot = vt_slots_from_ipc(slots, word);
    if (!slot) {
        status = WASMOS_ERR_VT_BAD_TTY_ID;
    } else if (slot->kind != VT_SLOT_PSEUDO) {
        status = WASMOS_ERR_VT_PTY_NOT_PSEUDO;
    } else if (requester_context_id == 0u ||
               slot->header.owner_context_id != requester_context_id) {
        status = WASMOS_ERR_VT_PTY_NOT_OWNER;
    }
    if (out_status) {
        *out_status = status;
    }
    return status == WASMOS_OK ? slot : NULL;
}

void vt_slots_close_pseudo(vt_slots_t* slots, vt_slot_t* slot, const vt_slot_close_ops_t* ops) {
    if (!slot || slot->kind != VT_SLOT_PSEUDO) {
        return;
    }
    uint32_t number = slot->number;
    int32_t reader = slot->reader_ep;
    int32_t writer = slot->writer_ep;
    (void)vt_slots_free(slots, number);
    if (!ops) {
        return;
    }
    if (ops->closed) {
        ops->closed(number, ops->user);
    }
    if (!ops->hangup) {
        return;
    }
    if (reader >= 0) {
        ops->hangup(reader, number, ops->user);
    }
    if (writer >= 0 && writer != reader) {
        ops->hangup(writer, number, ops->user);
    }
}

uint32_t vt_slots_release_owner(vt_slots_t* slots, uint32_t owner_context_id,
                                const vt_slot_close_ops_t* ops) {
    uint32_t closed = 0;
    list_iter_t it;
    /* The walk survives freeing the slot it is on (vt_slots_first). */
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        if (slot->kind == VT_SLOT_PSEUDO && slot->header.owner_context_id == owner_context_id) {
            vt_slots_close_pseudo(slots, slot, ops);
            closed++;
        }
    }
    return closed;
}

/* Whether the requester `peer` may become `slot`'s reader or writer: anyone
 * for a fixed slot, only a process the slot controls for a pseudo slot. */
static int vt_slot_admits(const vt_slot_t* slot, const vt_peer_t* peer) {
    if (slot->kind != VT_SLOT_PSEUDO) {
        return 1;
    }
    return peer && peer->known && peer->ctty == slot->number;
}

int vt_slot_claim_reader(vt_slot_t* slot, int32_t endpoint, const vt_peer_t* peer) {
    if (slot->reader_ep == endpoint) {
        return WASMOS_OK;
    }
    if (slot->reader_ep >= 0) {
        return WASMOS_ERR_VT_READER_BUSY;
    }
    if (!vt_slot_admits(slot, peer)) {
        return WASMOS_ERR_VT_PTY_NOT_CTTY;
    }
    slot->reader_ep = endpoint;
    return WASMOS_OK;
}

int vt_slot_register_writer(vt_slot_t* slot, int32_t endpoint, const vt_peer_t* peer) {
    if (!vt_slot_admits(slot, peer)) {
        return WASMOS_ERR_VT_PTY_NOT_CTTY;
    }
    slot->writer_ep = endpoint;
    return WASMOS_OK;
}

int vt_slot_needs_peer(const vt_slot_t* slot, int32_t endpoint, int for_reader) {
    if (slot->kind != VT_SLOT_PSEUDO) {
        return 0;
    }
    return !for_reader || slot->reader_ep != endpoint;
}

int vt_pty_input_check(int32_t offset, int32_t size, const vt_pty_input_t* hdr) {
    const int64_t header = (int64_t)sizeof(vt_pty_input_t);
    if (offset < 0 || (int64_t)size < header || (int64_t)offset + (int64_t)size > INT32_MAX) {
        return WASMOS_ERR_VT_PTY_BAD_INPUT;
    }
    if (hdr && (int64_t)hdr->len > (int64_t)size - header) {
        return WASMOS_ERR_VT_PTY_BAD_INPUT;
    }
    return WASMOS_OK;
}

void vt_slot_input(const vt_ldisc_t* ld, vt_slot_t* slot, const uint8_t* bytes, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        vt_ldisc_input(ld, &slot->tty, bytes[i]);
    }
}

int vt_pty_grid_check(const vt_pty_grid_header_t* hdr, uint32_t* out_bytes) {
    if (!hdr || hdr->magic != VT_PTY_GRID_MAGIC || hdr->version != VT_PTY_GRID_VERSION ||
        hdr->header_size < (uint32_t)sizeof(vt_pty_grid_header_t) || hdr->cols == 0 ||
        hdr->rows == 0 || hdr->cols > VT_MAX_COLS || hdr->rows > VT_MAX_ROWS) {
        return WASMOS_ERR_VT_PTY_BAD_GRID;
    }
    uint64_t bytes = (uint64_t)hdr->header_size +
                     (uint64_t)hdr->cols * hdr->rows * (uint64_t)sizeof(vt_pty_cell_t);
    if (bytes > (uint64_t)INT32_MAX) {
        return WASMOS_ERR_VT_PTY_BAD_GRID;
    }
    if (out_bytes) {
        *out_bytes = (uint32_t)bytes;
    }
    return WASMOS_OK;
}

int vt_slot_pty_attach(vt_slot_t* slot, int32_t buffer, int32_t master_ep,
                       const vt_pty_grid_header_t* hdr) {
    if (!slot || vt_pty_grid_check(hdr, NULL) != WASMOS_OK ||
        vt_slot_regrid(slot, hdr->cols, hdr->rows) != WASMOS_OK) {
        return WASMOS_ERR_VT_PTY_BAD_GRID;
    }
    slot->pty_grid_buffer = buffer;
    slot->pty_master_ep = master_ep;
    slot->pty_header_size = hdr->header_size;
    slot->pty_dirty_sent = 0;
    return WASMOS_OK;
}

int vt_slot_pty_touch(vt_slot_t* slot) {
    if (!slot || slot->pty_grid_buffer < 0 || slot->pty_dirty_sent) {
        return 0;
    }
    slot->pty_dirty_sent = 1;
    return 1;
}

void vt_slot_pty_dirty_lost(vt_slot_t* slot) {
    slot->pty_dirty_sent = 0;
}

uint32_t vt_slot_pty_fetched(vt_slot_t* slot) {
    slot->pty_generation++;
    slot->pty_dirty_sent = 0;
    return slot->pty_generation;
}

void vt_slot_pty_fill_header(const vt_slot_t* slot, vt_pty_grid_header_t* hdr) {
    hdr->cursor_col = slot->tty.cursor_col;
    hdr->cursor_row = slot->tty.cursor_row;
    hdr->flags = slot->tty.cursor_visible ? VT_PTY_GRID_CURSOR_VISIBLE : 0u;
    hdr->generation = slot->pty_generation;
}

int vt_slots_pty_input(vt_slots_t* slots, const vt_ldisc_t* ld, const vt_pty_xfer_t* xfer,
                       uint32_t requester_context_id, int32_t buffer, int32_t offset, int32_t size,
                       uint32_t* out_taken) {
    *out_taken = 0;
    int status = vt_pty_input_check(offset, size, NULL);
    if (status != WASMOS_OK) {
        return status;
    }
    if (xfer->lent_by(xfer->user, buffer, requester_context_id, WASMOS_BUFFER_GRANT_READ) != 0) {
        return WASMOS_ERR_VT_PTY_NOT_LENT;
    }
    vt_pty_input_t hdr;
    if (xfer->read(xfer->user, buffer, &hdr, (uint32_t)sizeof(hdr), offset) != 0) {
        return WASMOS_ERR_VT_PTY_BAD_INPUT;
    }
    status = vt_pty_input_check(offset, size, &hdr);
    if (status != WASMOS_OK) {
        return status;
    }
    vt_slot_t* slot = vt_slots_pty_lookup(slots, (int32_t)hdr.slot, requester_context_id, &status);
    if (!slot) {
        return status;
    }
    /* The bytes are read whole before any is fed, so a request either types
     * all it is answered for or nothing. vt_pty_input_check bounded
     * offset + size by INT32_MAX, so the offset fits the buffer call's int32. */
    uint8_t bytes[VT_PTY_INPUT_MAX];
    uint32_t want = hdr.len < VT_PTY_INPUT_MAX ? hdr.len : VT_PTY_INPUT_MAX;
    if (want != 0u &&
        xfer->read(xfer->user, buffer, bytes, want, offset + (int32_t)sizeof(hdr)) != 0) {
        return WASMOS_ERR_VT_PTY_BAD_INPUT;
    }
    vt_slot_input(ld, slot, bytes, want);
    *out_taken = want;
    return WASMOS_OK;
}

int vt_slots_pty_attach(vt_slots_t* slots, const vt_pty_xfer_t* xfer, uint32_t requester_context_id,
                        int32_t slot_word, int32_t buffer, int32_t master_ep) {
    int status = WASMOS_OK;
    vt_slot_t* slot = vt_slots_pty_lookup(slots, slot_word, requester_context_id, &status);
    if (!slot) {
        return status;
    }
    /* Fetches write the grid, so it is lent READ|WRITE or not at all; a grid
     * refused here leaves the slot's working one in place. */
    if (xfer->lent_by(xfer->user,
                      buffer,
                      requester_context_id,
                      WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) != 0) {
        return WASMOS_ERR_VT_PTY_NOT_LENT;
    }
    vt_pty_grid_header_t hdr;
    uint32_t bytes = 0;
    uint8_t last = 0;
    if (xfer->read(xfer->user, buffer, &hdr, (uint32_t)sizeof(hdr), 0) != 0 ||
        vt_pty_grid_check(&hdr, &bytes) != WASMOS_OK ||
        xfer->read(xfer->user, buffer, &last, 1u, (int32_t)bytes - 1) != 0) {
        return WASMOS_ERR_VT_PTY_BAD_GRID;
    }
    return vt_slot_pty_attach(slot, buffer, master_ep, &hdr);
}

int vt_slots_pty_fetch(vt_slots_t* slots, const vt_pty_xfer_t* xfer, uint32_t requester_context_id,
                       int32_t slot_word, uint32_t view, uint32_t* out_generation,
                       uint32_t* out_view) {
    int status = WASMOS_OK;
    vt_slot_t* slot = vt_slots_pty_lookup(slots, slot_word, requester_context_id, &status);
    if (!slot) {
        return status;
    }
    if (slot->pty_grid_buffer < 0) {
        return WASMOS_ERR_VT_PTY_NOT_ATTACHED;
    }
    if (xfer->lent_by(
            xfer->user, slot->pty_grid_buffer, requester_context_id, WASMOS_BUFFER_GRANT_WRITE) !=
        0) {
        return WASMOS_ERR_VT_PTY_NOT_LENT;
    }
    /* The view is drawn into the slot's grid and cursor, which a pseudo slot
     * uses for nothing else; a view other than the live screen leaves them
     * dirty. */
    wasmos_term_cursor_t cursor = {0u, 0u, 0u};
    view = wasmos_term_draw(slot->tty.term, view, slot->tty.cells, &cursor);
    slot->tty.cursor_col = cursor.col;
    slot->tty.cursor_row = cursor.row;
    slot->tty.cursor_visible = cursor.visible;
    slot->dirty = view != 0u;
    uint32_t generation = vt_slot_pty_fetched(slot);
    vt_pty_grid_header_t hdr;
    vt_slot_pty_fill_header(slot, &hdr);
    /* The grid's row stride is its width, so the rows are contiguous in the
     * buffer's layout. */
    const uint32_t cells = (uint32_t)slot->tty.cols * slot->tty.rows;
    const uint32_t vt_fields = (uint32_t)offsetof(vt_pty_grid_header_t, cursor_col);
    if (xfer->write(xfer->user,
                    slot->pty_grid_buffer,
                    slot->tty.cells,
                    cells * (uint32_t)sizeof(vt_cell_t),
                    (int32_t)slot->pty_header_size) != 0 ||
        xfer->write(xfer->user,
                    slot->pty_grid_buffer,
                    (const uint8_t*)&hdr + vt_fields,
                    (uint32_t)sizeof(hdr) - vt_fields,
                    (int32_t)vt_fields) != 0) {
        return WASMOS_ERR_VT_PTY_BAD_GRID;
    }
    *out_generation = generation;
    *out_view = view;
    return WASMOS_OK;
}
