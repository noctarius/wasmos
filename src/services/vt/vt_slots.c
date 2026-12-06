/* vt_slots.c - the vt's slot table (vt_slots.h). */
#include "vt_slots.h"

#include <stdlib.h>
#include <string.h>

/* Slots per backing chunk: the fixed slots fit in one, and a pseudo slot is
 * rare enough that a small chunk wastes nothing. */
#define VT_SLOTS_CHUNK 4u

void vt_slot_reset(vt_slot_t* slot) {
    vt_cell_t* cells = slot->tty.cells;
    uint16_t cols = slot->tty.cols;
    uint16_t rows = slot->tty.rows;
    memset(&slot->tty, 0, sizeof(slot->tty));
    slot->tty.slot = slot->number;
    slot->tty.cols = cols;
    slot->tty.rows = rows;
    slot->tty.cells = cells;
    slot->tty.fg = 15;
    slot->tty.cursor_visible = 1;
    slot->tty.input_history_nav = -1;
    vt_outmux_init(&slot->outmux);
    if (cells) {
        memset(cells, 0, VT_SLOT_CELLS * (uint32_t)sizeof(vt_cell_t));
        for (uint32_t i = 0; i < VT_SLOT_CELLS; ++i) {
            cells[i].fg = 15;
        }
    }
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
    vt_cell_t* cells = (vt_cell_t*)malloc(VT_SLOT_CELLS * (uint32_t)sizeof(vt_cell_t));
    if (!cells) {
        (void)idtable_free(&slots->table, slot->header.id);
        if (out_status) {
            *out_status = WASMOS_NOMEM;
        }
        return NULL;
    }
    slot->number = slot->header.id - 1u;
    slot->kind = kind;
    slot->tty.cells = cells;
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

int vt_slots_init(vt_slots_t* slots, uint32_t fixed_count, uint32_t owner_context_id) {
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

/* A narrower stride copies forward (every destination index is at or below its
 * source), a wider one backward (at or above), so no cell is overwritten before
 * it is read. */
int vt_slot_regrid(vt_slot_t* slot, uint16_t cols, uint16_t rows) {
    if (cols == 0u || rows == 0u || cols > VT_MAX_COLS || rows > VT_MAX_ROWS) {
        return WASMOS_INVAL;
    }
    vt_tty_t* tty = &slot->tty;
    uint16_t old_cols = tty->cols;
    uint16_t old_rows = tty->rows;
    if (cols == old_cols && rows == old_rows) {
        return WASMOS_OK;
    }
    uint16_t keep_rows = rows < old_rows ? rows : old_rows;
    uint16_t keep_cols = cols < old_cols ? cols : old_cols;
    vt_cell_t blank = {.ch = 0u, .fg = 15u, .bg = 0u, .attr = 0u, ._pad = 0u};
    vt_cell_t* cells = tty->cells;
    if (cells) {
        if (cols <= old_cols) {
            for (uint32_t r = 0; r < keep_rows; ++r) {
                for (uint32_t c = 0; c < cols; ++c) {
                    cells[r * cols + c] = cells[r * old_cols + c];
                }
            }
        } else {
            for (uint32_t r = keep_rows; r-- > 0;) {
                for (uint32_t c = cols; c-- > 0;) {
                    cells[r * cols + c] = c < keep_cols ? cells[r * old_cols + c] : blank;
                }
            }
        }
        for (uint32_t i = (uint32_t)keep_rows * cols; i < (uint32_t)rows * cols; ++i) {
            cells[i] = blank;
        }
    }
    if (tty->cursor_row >= rows) {
        tty->cursor_row = (uint16_t)(rows - 1u);
    }
    if (tty->cursor_col >= cols) {
        tty->cursor_col = (uint16_t)(cols - 1u);
    }
    tty->cursor_saved_valid = 0;
    tty->cols = cols;
    tty->rows = rows;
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
