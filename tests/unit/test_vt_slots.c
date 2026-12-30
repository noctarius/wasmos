/* test_vt_slots.c - the vt's slot table (src/services/vt/vt_slots.c).
 *
 * The fixed slots vt-0..vt-3 exist from init under exactly those numbers,
 * because every peer names a slot by number (ctty, console-ring records,
 * VT_IPC_* arguments). A slot starts white on black with its cursor visible,
 * its grid blank and no reader or writer. More slots can be allocated without
 * a fixed ceiling, and a freed slot's number is not handed out again, so
 * output still tagged with a closed session's number cannot reach a later
 * one -- not even after the id counter wraps. A slot is found by the endpoint
 * of its reader or writer, and a walk survives freeing the slot it is on.
 *
 * Every text slot owns a terminal (wasmos/libterm.h), and its grid and cursor
 * are that terminal's screen as last drawn (vt_slot_sync). A pseudo slot has
 * neither: its master runs the terminal.
 *
 * vt-0 is the GUI slot and vt-1..vt-3 are text slots. A pseudo slot, which its
 * master renders, is refused as the visible slot and as the serial-bound
 * slot, each with its own code; the GUI slot cannot be serial-bound either.
 * The vt starts a shell itself only on a text slot that has none.
 *
 * Every slot has its own geometry, starting at 80x25. Re-laying one slot out
 * keeps the left of its text and, when it loses rows, its rows down to the
 * cursor's, scrolling the top ones off only as far as the cursor's row needs;
 * it blanks what is new, clamps its cursor and leaves every other slot alone; a geometry of 0 or
 * beyond the grid's capacity is refused without a change. A framebuffer geometry change re-lays the
 * GUI and text slots and leaves a pseudo slot at the window size its master
 * set, which only its owner sets, within 1..VT_PTY_MAX_COLS x
 * 1..VT_PTY_MAX_ROWS.
 *
 * Slot numbers cross IPC as the bits of a signed argument word, so a slot
 * whose number has bit 31 set arrives negative and must still be found.
 *
 * A pseudo slot belongs to the master context that opened it, up to
 * VT_PTY_PER_OWNER_MAX at once and VT_PTY_SLOTS_MAX across all masters; the
 * fixed slots never count against either.
 * Every VT_PTY_* request names its slot, and one for a slot that does not
 * exist, is not a pseudo slot, or belongs to another context is refused with
 * its own code. Closing a pseudo slot frees it and hangs up its reader and
 * writer, each endpoint once; a master's end closes every pseudo slot it holds
 * and nothing else. Only a process the pseudo slot controls (its ctty is the
 * slot) may become its reader or writer; a fixed slot keeps its first-come
 * reader and replaceable writer.
 *
 * A VT_PTY_INPUT_REQ descriptor is accepted only when its header and the bytes
 * it announces lie within the size the request was sent with, at an offset
 * the buffer calls can address. Its bytes go through the slot's line
 * discipline like serial input: a typed line is echoed into the slot and wakes
 * its reader when Enter queues it. A request is fed whole, up to
 * VT_PTY_INPUT_MAX bytes, or not at all: one whose bytes cannot all be read
 * types nothing.
 *
 * A pseudo slot's output stream is attached only from a descriptor of the
 * right version naming a ring of VT_PTY_RING_MIN_BYTES..VT_PTY_RING_MAX_BYTES
 * that its owner lent READ|WRITE, that holds an initialised ring, and whose
 * doorbell the vt can ring; a refused attach leaves the earlier stream, and
 * re-attaching or closing unmaps the ring the slot held. Output reaches the
 * ring as the program wrote it with "\n" as "\r\n", and every write that
 * reached the ring rings the master's doorbell. Output written before a ring
 * is attached, or while the ring is full, waits in order and moves on when
 * the ring is attached or the master reports room, so a burst many times the
 * ring's size arrives whole. Past VT_PTY_BACKLOG_MAX waiting bytes output is
 * dropped: the ring's overflow flag is raised and a line naming the bytes
 * lost takes their place.
 *
 * The vt holds a grant on every master's buffers, so it acts on a buffer only
 * when the requesting master lent it with the rights the request uses: one
 * master cannot attach another's ring, set its window size from another's
 * buffer, or type from another's buffer.
 *
 * vt_slots.c is linked with the shared idtable and list (src/shared) and
 * libterm (src/libterm over libs/libtsm) over the host heap.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_slots.h"
#include "wasmos/api.h"
#include "wasmos_driver_abi.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define VT_TEST_OWNER 7u
#define VT_TEST_MASTER 21u
#define VT_TEST_OTHER 22u

/* A master's transfer buffers as the vt sees them through vt_pty_xfer_t. A
 * buffer was lent to the vt by `lender` with `rights`, and answers the reads
 * and writes those rights allow within its size. */
#define FAKE_BUFFERS 3
#define FAKE_BUFFER_BYTES 65536u

typedef struct {
    /* Aligned as a transfer buffer's window is, for the ring header. */
    uint8_t bytes[FAKE_BUFFER_BYTES] __attribute__((aligned(64)));
    uint32_t size;
    uint32_t lender;
    uint32_t rights;
} fake_buffer_t;

static fake_buffer_t g_fake[FAKE_BUFFERS];

static fake_buffer_t* fake_get(int32_t buffer) {
    if (buffer < 1 || buffer > FAKE_BUFFERS || g_fake[buffer - 1].size == 0u) {
        return NULL;
    }
    return &g_fake[buffer - 1];
}

static int fake_read(void* user, int32_t buffer, void* dst, uint32_t len, int32_t offset) {
    (void)user;
    fake_buffer_t* b = fake_get(buffer);
    if (!b || !(b->rights & WASMOS_BUFFER_GRANT_READ) || offset < 0 ||
        (uint64_t)offset + len > b->size) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    memcpy(dst, b->bytes + offset, len);
    return 0;
}

static int fake_lent_by(void* user, int32_t buffer, uint32_t lender, uint32_t rights) {
    (void)user;
    fake_buffer_t* b = fake_get(buffer);
    if (!b) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if (b->lender != lender) {
        return WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    }
    return (b->rights & rights) == rights ? 0 : WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS;
}

/* A ring buffer maps where its bytes are, under borrow FAKE_BORROW_BASE +
 * buffer, when its lender lent it READ|WRITE and it holds `bytes`. */
#define FAKE_BORROW_BASE 100

static int fake_map(void* user, int32_t buffer, uint32_t lender, uint32_t bytes, void** out_base,
                    int32_t* out_borrow) {
    const uint32_t rw = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    int rc = fake_lent_by(user, buffer, lender, rw);
    if (rc != 0) {
        return rc;
    }
    fake_buffer_t* b = fake_get(buffer);
    if (!vt_pty_ring_object_fits(b->size, bytes)) {
        return WASMOS_ERR_VT_PTY_BAD_STREAM;
    }
    *out_base = b->bytes;
    *out_borrow = FAKE_BORROW_BASE + buffer;
    return 0;
}

/* Every unmap and every ring, in order; the endpoint FAKE_DEAD_BELL refuses
 * its rings. */
#define FAKE_DEAD_BELL 666

typedef struct {
    int32_t unmapped[8];
    uint32_t unmaps;
    int32_t rung[64];
    uint32_t rings;
} fake_log_t;

static fake_log_t g_log;

static void fake_unmap(void* user, int32_t borrow) {
    (void)user;
    if (g_log.unmaps < 8u) {
        g_log.unmapped[g_log.unmaps] = borrow;
    }
    g_log.unmaps++;
}

static int fake_notify(void* user, int32_t endpoint) {
    (void)user;
    if (endpoint == FAKE_DEAD_BELL) {
        return WASMOS_DENIED;
    }
    if (g_log.rings < 64u) {
        g_log.rung[g_log.rings] = endpoint;
    }
    g_log.rings++;
    return 0;
}

/* Every endpoint is VT_TEST_MASTER's but FAKE_OTHERS_BELL, which is
 * VT_TEST_OTHER's, and FAKE_VT_BELL, the vt's own. */
#define FAKE_OTHERS_BELL 50
#define FAKE_VT_BELL 60

static int fake_owner(void* user, int32_t endpoint, uint32_t* out_context) {
    (void)user;
    *out_context = endpoint == FAKE_OTHERS_BELL ? VT_TEST_OTHER
                   : endpoint == FAKE_VT_BELL   ? VT_TEST_OWNER
                                                : VT_TEST_MASTER;
    return 0;
}

static const vt_pty_xfer_t g_fake_xfer = {
    .read = fake_read,
    .lent_by = fake_lent_by,
    .map = fake_map,
    .unmap = fake_unmap,
    .notify = fake_notify,
    .owner = fake_owner,
    .user = NULL,
};

static fake_buffer_t* fake_reset(int32_t buffer, uint32_t size) {
    fake_buffer_t* b = &g_fake[buffer - 1];
    memset(b, 0, sizeof(*b));
    b->size = size;
    b->lender = VT_TEST_MASTER;
    b->rights = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    return b;
}

static void init_fixed(vt_slots_t* slots) {
    memset(slots, 0, sizeof(*slots));
    memset(&g_log, 0, sizeof(g_log));
    CHECK(vt_slots_init(slots, VT_FIXED_SLOTS, VT_TEST_OWNER, NULL, &g_fake_xfer) == WASMOS_OK,
          "init");
}

/* Output for `slot` as a program writes it: into its terminal, then drawn. */
static void term_write(vt_slot_t* slot, const char* text) {
    wasmos_term_input(slot->tty.term, (const uint8_t*)text, (uint32_t)strlen(text));
    vt_slot_sync(slot);
}

/* A key the terminal encodes reaches the screen too when the program turned
 * local echo on (SRM reset, CSI 12 l), so the slot is due a draw; without
 * local echo it reaches only the program, and the slot needs none. */
static void test_a_locally_echoed_key_marks_the_slot_for_drawing(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 1u);
    if (!slot) {
        CHECK(0, "slot 1");
        vt_slots_destroy(&slots);
        return;
    }
    term_write(slot, "\x1b[3;1H");
    vt_slot_key(slot, WASMOS_TERM_KEY_UP, 0u);
    CHECK(slot->dirty == 0u, "without local echo a key leaves the screen and the slot alone");
    term_write(slot, "\x1b[12l");
    CHECK(slot->dirty == 0u && slot->tty.cursor_row == 2u, "drawn, cursor on row 2");
    vt_slot_key(slot, WASMOS_TERM_KEY_UP, 0u);
    CHECK(slot->dirty != 0u, "the echoed key marks the slot");
    vt_slot_sync(slot);
    CHECK(slot->tty.cursor_row == 1u, "the echoed cursor-up moved the cursor");
    vt_slots_destroy(&slots);
}

static void test_the_fixed_slots_exist_under_their_numbers(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        vt_slot_t* slot = vt_slots_get(&slots, n);
        CHECK(slot != NULL, "fixed slot present");
        if (slot) {
            CHECK(slot->number == n, "fixed slot number");
            CHECK(slot->tty.slot == n, "the tty knows its slot");
        }
    }
    CHECK(vt_slots_get(&slots, VT_FIXED_SLOTS) == NULL, "no slot past the fixed ones");
    CHECK(vt_slots_get(&slots, UINT32_MAX) == NULL, "UINT32_MAX is no slot");
    vt_slots_destroy(&slots);
}

static void test_a_slot_starts_reset(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 2);
    CHECK(slot != NULL, "slot 2");
    if (slot) {
        CHECK(slot->tty.term != NULL, "a terminal open");
        CHECK(slot->tty.cursor_visible == 1, "cursor visible");
        CHECK(slot->tty.input_history_nav == -1, "not navigating history");
        CHECK(slot->tty.input_canonical == 0 && slot->tty.input_echo == 0, "raw, no echo");
        CHECK(slot->tty.input_q_head == slot->tty.input_q_tail, "input queue empty");
        CHECK(slot->reader_ep == -1 && slot->writer_ep == -1, "no reader or writer");
        CHECK(slot->cli_spawned == 0, "no shell asked for");
        CHECK(slot->tty.cells != NULL, "grid allocated");
        if (slot->tty.cells) {
            int blank = 1;
            for (uint32_t i = 0; i < VT_SLOT_CELLS; ++i) {
                const vt_cell_t* c = &slot->tty.cells[i];
                if (c->ch != 0 || c->fg != WASMOS_TERM_COLOR_DEFAULT ||
                    c->bg != WASMOS_TERM_COLOR_DEFAULT || c->attr != 0) {
                    blank = 0;
                    break;
                }
            }
            CHECK(blank, "every cell blank in the default colours");
        }
    }
    vt_slots_destroy(&slots);
}

static void test_reset_clears_state_but_keeps_grid_and_registration(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 1);
    CHECK(slot != NULL, "slot 1");
    if (slot) {
        vt_cell_t* cells = slot->tty.cells;
        slot->reader_ep = 11;
        slot->writer_ep = 12;
        slot->tty.input_q_tail = 5;
        term_write(slot, "x\x1b[33m\x1b[10;1H");
        CHECK(cells[0].ch == 'x' && slot->tty.cursor_row == 9, "written");
        vt_slot_reset(slot);
        CHECK(slot->tty.cells == cells, "grid kept");
        CHECK(cells[0].ch == 0 && cells[0].fg == WASMOS_TERM_COLOR_DEFAULT, "grid blanked");
        CHECK(slot->tty.cursor_row == 0, "cursor home");
        term_write(slot, "y");
        CHECK(cells[0].ch == 'y' && cells[0].fg == WASMOS_TERM_COLOR_DEFAULT,
              "the terminal's colours reset");
        CHECK(slot->tty.input_q_head == slot->tty.input_q_tail, "queue emptied");
        CHECK(slot->reader_ep == 11 && slot->writer_ep == 12, "registration kept");
    }
    vt_slots_destroy(&slots);
}

static void test_slots_grow_past_the_fixed_ones(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    /* Well past one backing chunk, so the table has to grow. */
    for (uint32_t i = 0; i < 40; ++i) {
        int status = -1;
        vt_slot_t* slot = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, &status);
        CHECK(slot != NULL && status == WASMOS_OK, "alloc");
        if (slot) {
            CHECK(slot->number == VT_FIXED_SLOTS + i, "next number");
            CHECK(vt_slots_get(&slots, slot->number) == slot, "found by number");
        }
    }
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        vt_slot_t* slot = vt_slots_get(&slots, n);
        CHECK(slot != NULL && slot->number == n, "fixed slots untouched by growth");
    }
    vt_slots_destroy(&slots);
}

static void test_a_freed_number_is_not_handed_out_again(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* first = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(first != NULL, "alloc");
    uint32_t freed = first ? first->number : 0;
    CHECK(vt_slots_free(&slots, freed) == WASMOS_OK, "free");
    CHECK(vt_slots_get(&slots, freed) == NULL, "freed slot is gone");
    CHECK(vt_slots_free(&slots, freed) == WASMOS_NOENT, "double free refused");
    vt_slot_t* next = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(next != NULL && next->number != freed, "freed number not reused");
    vt_slots_destroy(&slots);
}

static void test_a_wrapped_counter_skips_the_live_slots(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    /* Two ids before the reserved IDTABLE_ID_NONE: the next allocation takes
     * the last id below it, the one after wraps back to the low ids, which
     * vt-0..vt-3 still hold. */
    idtable_test_set_next_id(&slots.table, IDTABLE_ID_NONE - 1u, 0);
    vt_slot_t* high = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(high != NULL && high->number == IDTABLE_ID_NONE - 2u, "last number before the wrap");
    vt_slot_t* wrapped = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(wrapped != NULL, "alloc after wrap");
    if (wrapped) {
        CHECK(wrapped->number >= VT_FIXED_SLOTS, "wrapped allocation skips the fixed slots");
    }
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        vt_slot_t* slot = vt_slots_get(&slots, n);
        CHECK(slot != NULL && slot->number == n, "fixed slot still resolves");
    }
    vt_slots_destroy(&slots);
}

static void test_a_slot_is_found_by_its_reader_or_writer(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* s0 = vt_slots_get(&slots, 0);
    vt_slot_t* s2 = vt_slots_get(&slots, 2);
    if (s0 && s2) {
        s0->reader_ep = 40;
        s2->writer_ep = 41;
        s2->reader_ep = 42;
    }
    CHECK(vt_slots_find_endpoint(&slots, 40) == s0, "by reader");
    CHECK(vt_slots_find_endpoint(&slots, 41) == s2, "by writer");
    CHECK(vt_slots_find_endpoint(&slots, 42) == s2, "by reader of a written slot");
    CHECK(vt_slots_find_endpoint(&slots, 43) == NULL, "unknown endpoint");
    CHECK(vt_slots_find_endpoint(&slots, -1) == NULL, "negative endpoint matches no free role");
    vt_slots_destroy(&slots);
}

static void test_a_walk_survives_freeing_the_current_slot(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    for (uint32_t i = 0; i < 6; ++i) {
        (void)vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    }
    uint32_t seen = 0;
    list_iter_t it;
    for (vt_slot_t* slot = vt_slots_first(&slots, &it); slot; slot = vt_slots_next(&it)) {
        seen++;
        if (slot->number >= VT_FIXED_SLOTS) {
            CHECK(vt_slots_free(&slots, slot->number) == WASMOS_OK, "free during walk");
        }
    }
    CHECK(seen == VT_FIXED_SLOTS + 6u, "every slot visited once");
    uint32_t left = 0;
    for (vt_slot_t* slot = vt_slots_first(&slots, &it); slot; slot = vt_slots_next(&it)) {
        left++;
        CHECK(slot->number < VT_FIXED_SLOTS, "only fixed slots remain");
    }
    CHECK(left == VT_FIXED_SLOTS, "fixed slots remain");
    vt_slots_destroy(&slots);
}

static void test_the_fixed_slots_have_their_kinds(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* gui = vt_slots_get(&slots, 0);
    CHECK(gui != NULL && gui->kind == VT_SLOT_GUI, "vt-0 is the GUI slot");
    for (uint32_t n = 1; n < VT_FIXED_SLOTS; ++n) {
        vt_slot_t* slot = vt_slots_get(&slots, n);
        CHECK(slot != NULL && slot->kind == VT_SLOT_TEXT, "vt-1.. are text slots");
    }
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(pseudo != NULL && pseudo->kind == VT_SLOT_PSEUDO, "allocated with its kind");
    vt_slots_destroy(&slots);
}

static void test_a_pseudo_slot_cannot_become_visible(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(vt_slot_may_show(vt_slots_get(&slots, 0)) == WASMOS_OK, "GUI slot may be shown");
    CHECK(vt_slot_may_show(vt_slots_get(&slots, 2)) == WASMOS_OK, "text slot may be shown");
    CHECK(pseudo && vt_slot_may_show(pseudo) == WASMOS_ERR_VT_SWITCH_SLOT_PSEUDO,
          "pseudo slot refused");
    vt_slots_destroy(&slots);
}

static void test_only_a_text_slot_binds_to_serial(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(vt_slot_may_bind_serial(vt_slots_get(&slots, 3)) == WASMOS_OK, "text slot binds");
    CHECK(vt_slot_may_bind_serial(vt_slots_get(&slots, 0)) == WASMOS_ERR_VT_SERIAL_SLOT_GUI,
          "GUI slot refused");
    CHECK(pseudo && vt_slot_may_bind_serial(pseudo) == WASMOS_ERR_VT_SERIAL_SLOT_PSEUDO,
          "pseudo slot refused");
    vt_slots_destroy(&slots);
}

static void test_the_vt_starts_a_shell_only_on_an_empty_text_slot(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* text = vt_slots_get(&slots, 2);
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(text && vt_slot_wants_lazy_cli(text), "empty text slot wants a shell");
    CHECK(!vt_slot_wants_lazy_cli(vt_slots_get(&slots, 0)), "GUI slot never");
    CHECK(pseudo && !vt_slot_wants_lazy_cli(pseudo), "pseudo slot never: its master spawns");
    if (text) {
        text->writer_ep = 9;
        CHECK(!vt_slot_wants_lazy_cli(text), "a slot with a writer has its shell");
        text->writer_ep = -1;
        text->cli_spawned = 1;
        CHECK(!vt_slot_wants_lazy_cli(text), "a slot already asked for");
    }
    vt_slots_destroy(&slots);
}

/* Write `text` at the start of screen row `row` (0-based) of `slot`. */
static void put_text(vt_slot_t* slot, uint16_t row, const char* text) {
    char at[16];
    (void)snprintf(at, sizeof(at), "\x1b[%u;1H", (unsigned)row + 1u);
    term_write(slot, at);
    term_write(slot, text);
}

/* Whether screen row `row` starts with `text`; a space matches the 0 a drawn
 * space comes out as (wasmos_term_cell_t). */
static int row_starts_with(const vt_slot_t* slot, uint16_t row, const char* text) {
    for (uint16_t c = 0; text[c]; ++c) {
        uint32_t ch = slot->tty.cells[(uint32_t)row * slot->tty.cols + c].ch;
        uint32_t want = text[c] == ' ' ? 0u : (uint32_t)(uint8_t)text[c];
        if (ch != want) {
            return 0;
        }
    }
    return 1;
}

static void test_a_slot_starts_at_the_default_geometry(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    vt_slot_t* text = vt_slots_get(&slots, 1);
    CHECK(text && text->tty.cols == VT_COLS_DEFAULT && text->tty.rows == VT_ROWS_DEFAULT,
          "text slot 80x25");
    CHECK(pseudo && pseudo->tty.cols == VT_COLS_DEFAULT && pseudo->tty.rows == VT_ROWS_DEFAULT,
          "pseudo slot 80x25");
    if (text) {
        text->tty.cols = 100;
        vt_slot_reset(text);
        CHECK(text->tty.cols == 100, "reset keeps the geometry");
    }
    vt_slots_destroy(&slots);
}

static void test_a_smaller_regrid_keeps_the_rows_with_the_cursor(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 2);
    vt_slot_t* other = vt_slots_get(&slots, 3);
    if (slot && other) {
        put_text(slot, 0, "scrolled off");
        put_text(slot, 15, "first line");
        put_text(slot, 16, "second");
        put_text(other, 0, "untouched");
        term_write(slot, "\x1b[25;71H");
        CHECK(slot->tty.cursor_row == 24 && slot->tty.cursor_col == 70, "cursor placed");
        CHECK(vt_slot_regrid(slot, 40, 10) == WASMOS_OK, "regrid");
        CHECK(slot->tty.cols == 40 && slot->tty.rows == 10, "new geometry");
        CHECK(row_starts_with(slot, 0, "first line"), "row 15 is row 0, at the new stride");
        CHECK(row_starts_with(slot, 1, "second"), "row 16 is row 1, at the new stride");
        CHECK(slot->tty.cursor_row == 9 && slot->tty.cursor_col == 39, "cursor clamped");
        term_write(slot, "\x1b[2J\x1b[1;1Htop\x1b[2;1H");
        CHECK(vt_slot_regrid(slot, 40, 5) == WASMOS_OK, "regrid again");
        CHECK(row_starts_with(slot, 0, "top") && slot->tty.cursor_row == 1,
              "with the cursor near the top, the top rows stay");
        CHECK(other->tty.cols == VT_COLS_DEFAULT && row_starts_with(other, 0, "untouched"),
              "other slot unchanged");
    }
    vt_slots_destroy(&slots);
}

static void test_a_wider_regrid_blanks_the_new_columns(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 2);
    if (slot) {
        char line[VT_COLS_DEFAULT + 1u];
        memset(line, 'x', VT_COLS_DEFAULT);
        line[VT_COLS_DEFAULT] = '\0';
        for (uint32_t r = 0; r < VT_ROWS_DEFAULT; ++r) {
            term_write(slot, line); /* the last character leaves a deferred wrap */
        }
        CHECK(vt_slot_regrid(slot, 120, 40) == WASMOS_OK, "regrid");
        int ok = 1;
        for (uint16_t r = 0; r < 40; ++r) {
            for (uint16_t c = 0; c < 120; ++c) {
                uint32_t want = (r < VT_ROWS_DEFAULT && c < VT_COLS_DEFAULT) ? 'x' : 0u;
                if (slot->tty.cells[(uint32_t)r * 120u + c].ch != want) {
                    ok = 0;
                }
            }
        }
        CHECK(ok, "old text at the new stride, everything new blank");
    }
    vt_slots_destroy(&slots);
}

static void test_a_regrid_out_of_range_changes_nothing(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_get(&slots, 1);
    if (slot) {
        CHECK(vt_slot_regrid(slot, 0, 10) == WASMOS_INVAL, "zero columns");
        CHECK(vt_slot_regrid(slot, 10, 0) == WASMOS_INVAL, "zero rows");
        CHECK(vt_slot_regrid(slot, VT_MAX_COLS + 1u, 10) == WASMOS_INVAL, "too wide");
        CHECK(vt_slot_regrid(slot, 10, VT_MAX_ROWS + 1u) == WASMOS_INVAL, "too tall");
        CHECK(slot->tty.cols == VT_COLS_DEFAULT && slot->tty.rows == VT_ROWS_DEFAULT,
              "geometry unchanged");
    }
    vt_slots_destroy(&slots);
}

static void test_a_framebuffer_change_leaves_a_pseudo_slot_alone(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* pseudo = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    if (pseudo) {
        CHECK(pseudo->tty.cells == NULL && pseudo->tty.term == NULL,
              "a pseudo slot has no grid and no terminal");
        pseudo->tty.cols = 60u;
        pseudo->tty.rows = 20u;
    }
    CHECK(vt_slots_follow_framebuffer(&slots, 128, 48) == WASMOS_OK, "follow");
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        vt_slot_t* slot = vt_slots_get(&slots, n);
        CHECK(slot && slot->tty.cols == 128 && slot->tty.rows == 48, "fixed slot follows");
    }
    if (pseudo) {
        CHECK(pseudo->tty.cols == 60 && pseudo->tty.rows == 20, "pseudo slot keeps its geometry");
    }
    CHECK(vt_slots_follow_framebuffer(&slots, 0, 48) == WASMOS_INVAL, "bad geometry refused");
    vt_slot_t* text = vt_slots_get(&slots, 1);
    CHECK(text && text->tty.cols == 128, "refused geometry changes nothing");
    vt_slots_destroy(&slots);
}

static void test_an_ipc_word_names_any_32_bit_slot(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    /* A slot whose number has bit 31 set travels as a negative IPC word. */
    idtable_test_set_next_id(&slots.table, 0x80000001u, 0);
    vt_slot_t* high = vt_slots_alloc(&slots, VT_TEST_OWNER, VT_SLOT_PSEUDO, NULL);
    CHECK(high != NULL && high->number == 0x80000000u, "slot with bit 31 set");
    if (high) {
        CHECK(vt_slots_from_ipc(&slots, (int32_t)high->number) == high, "its IPC word finds it");
    }
    CHECK(vt_slots_from_ipc(&slots, 2) == vt_slots_get(&slots, 2), "a fixed slot by word");
    CHECK(vt_slots_from_ipc(&slots, -1) == NULL, "a word naming no live slot");
    vt_slots_destroy(&slots);
}

typedef struct {
    int32_t endpoints[8];
    uint32_t numbers[8];
    uint32_t count;
    uint32_t closed[8];
    uint32_t closed_count;
} hangups_t;

static void record_closed(uint32_t number, void* user) {
    hangups_t* h = (hangups_t*)user;
    if (h->closed_count < 8u) {
        h->closed[h->closed_count] = number;
    }
    h->closed_count++;
}

static void record_hangup(int32_t endpoint, uint32_t number, void* user) {
    hangups_t* h = (hangups_t*)user;
    if (h->count < 8u) {
        h->endpoints[h->count] = endpoint;
        h->numbers[h->count] = number;
    }
    h->count++;
}

static void test_a_master_opens_a_pseudo_slot_it_owns(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    int status = 0;
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, &status);
    CHECK(slot != NULL && status == WASMOS_OK, "open");
    if (slot) {
        CHECK(slot->kind == VT_SLOT_PSEUDO, "kind");
        CHECK(slot->number >= VT_FIXED_SLOTS, "past the fixed slots");
        CHECK(slot->header.owner_context_id == VT_TEST_MASTER, "owner");
        CHECK(slot->reader_ep < 0 && slot->writer_ep < 0, "no shell yet");
        CHECK(vt_slots_pty_lookup(&slots, (int32_t)slot->number, VT_TEST_MASTER, &status) == slot &&
                  status == WASMOS_OK,
              "its master finds it");
    }
    vt_slots_destroy(&slots);
}

static void test_a_pseudo_request_is_refused_unless_it_names_an_owned_pseudo_slot(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    int status = 0;
    if (slot) {
        CHECK(vt_slots_pty_lookup(&slots, (int32_t)slot->number, VT_TEST_OTHER, &status) == NULL &&
                  status == WASMOS_ERR_VT_PTY_NOT_OWNER,
              "another context is refused");
        CHECK(vt_slots_pty_lookup(&slots, (int32_t)slot->number, 0u, &status) == NULL &&
                  status == WASMOS_ERR_VT_PTY_NOT_OWNER,
              "an unknown context is refused");
    }
    CHECK(vt_slots_pty_lookup(&slots, 1, VT_TEST_MASTER, &status) == NULL &&
              status == WASMOS_ERR_VT_PTY_NOT_PSEUDO,
          "a text slot is not a pseudo slot");
    CHECK(vt_slots_pty_lookup(&slots, 1, VT_TEST_OWNER, &status) == NULL &&
              status == WASMOS_ERR_VT_PTY_NOT_PSEUDO,
          "not even for the fixed slots' owner");
    CHECK(vt_slots_pty_lookup(&slots, 4242, VT_TEST_MASTER, &status) == NULL &&
              status == WASMOS_ERR_VT_BAD_TTY_ID,
          "a slot that does not exist");
    vt_slots_destroy(&slots);
}

static void test_a_master_holds_at_most_its_quota(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    int status = 0;
    for (uint32_t i = 0; i < VT_PTY_PER_OWNER_MAX; ++i) {
        CHECK(vt_slots_open_pseudo(&slots, VT_TEST_MASTER, &status) != NULL, "within quota");
    }
    CHECK(vt_slots_open_pseudo(&slots, VT_TEST_MASTER, &status) == NULL &&
              status == WASMOS_ERR_VT_PTY_NO_SLOT,
          "past quota");
    CHECK(vt_slots_open_pseudo(&slots, VT_TEST_OTHER, &status) != NULL,
          "another master is not starved");
    CHECK(vt_slots_open_pseudo(&slots, 0u, &status) == NULL && status == WASMOS_ERR_VT_PTY_NO_SLOT,
          "no slot for an unknown context");
    vt_slots_destroy(&slots);
}

/* All masters together hold at most VT_PTY_SLOTS_MAX pseudo slots; a closed
 * one makes room again. */
static void test_the_masters_together_hold_at_most_the_vt_wide_limit(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    int status = 0;
    vt_slot_t* last = NULL;
    for (uint32_t i = 0; i < VT_PTY_SLOTS_MAX; ++i) {
        last = vt_slots_open_pseudo(&slots, 100u + i / VT_PTY_PER_OWNER_MAX, &status);
        CHECK(last != NULL, "within the vt-wide limit");
    }
    uint32_t fresh_owner = 100u + VT_PTY_SLOTS_MAX;
    CHECK(vt_slots_open_pseudo(&slots, fresh_owner, &status) == NULL &&
              status == WASMOS_ERR_VT_PTY_NO_SLOT,
          "past the vt-wide limit, even for a master holding none");
    if (last) {
        vt_slots_close_pseudo(&slots, last, NULL);
    }
    CHECK(vt_slots_open_pseudo(&slots, fresh_owner, &status) != NULL, "a closed slot makes room");
    vt_slots_destroy(&slots);
}

static void test_the_fixed_slots_do_not_count_against_a_master(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    /* The fixed slots' owner opening pseudo slots still gets its full quota. */
    for (uint32_t i = 0; i < VT_PTY_PER_OWNER_MAX; ++i) {
        CHECK(vt_slots_open_pseudo(&slots, VT_TEST_OWNER, NULL) != NULL, "full quota");
    }
    vt_slots_destroy(&slots);
}

static void test_closing_frees_the_slot_and_hangs_up_reader_and_writer(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    uint32_t number = slot->number;
    slot->reader_ep = 40;
    slot->writer_ep = 41;
    hangups_t h;
    memset(&h, 0, sizeof(h));
    vt_slots_close_pseudo(&slots, slot, &(vt_slot_close_ops_t){record_closed, record_hangup, &h});
    CHECK(vt_slots_get(&slots, number) == NULL, "freed");
    CHECK(h.count == 2u, "two hangups");
    CHECK(h.endpoints[0] == 40 && h.endpoints[1] == 41, "reader then writer");
    CHECK(h.numbers[0] == number && h.numbers[1] == number, "naming the slot");
    CHECK(h.closed_count == 1u && h.closed[0] == number, "reported closed once");
    int status = 0;
    CHECK(vt_slots_pty_lookup(&slots, (int32_t)number, VT_TEST_MASTER, &status) == NULL &&
              status == WASMOS_ERR_VT_BAD_TTY_ID,
          "a closed slot is gone");
    vt_slot_t* next = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(next != NULL && next->number != number, "its number is not reused");
    vt_slots_destroy(&slots);
}

static void test_a_shell_that_reads_and_writes_is_hung_up_once(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    hangups_t h;
    memset(&h, 0, sizeof(h));
    if (slot) {
        slot->reader_ep = 40;
        slot->writer_ep = 40;
        vt_slots_close_pseudo(
            &slots, slot, &(vt_slot_close_ops_t){record_closed, record_hangup, &h});
        CHECK(h.count == 1u && h.endpoints[0] == 40, "one hangup");
    }
    slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    memset(&h, 0, sizeof(h));
    if (slot) {
        vt_slots_close_pseudo(
            &slots, slot, &(vt_slot_close_ops_t){record_closed, record_hangup, &h});
        CHECK(h.count == 0u, "no shell, no hangup");
        CHECK(h.closed_count == 1u, "but still reported closed");
    }
    vt_slots_destroy(&slots);
}

static void test_a_masters_end_closes_only_its_pseudo_slots(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* a = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* b = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* other = vt_slots_open_pseudo(&slots, VT_TEST_OTHER, NULL);
    CHECK(a && b && other, "open");
    if (!a || !b || !other) {
        vt_slots_destroy(&slots);
        return;
    }
    uint32_t na = a->number;
    uint32_t nb = b->number;
    uint32_t nother = other->number;
    a->reader_ep = 50;
    b->writer_ep = 51;
    other->reader_ep = 52;
    hangups_t h;
    memset(&h, 0, sizeof(h));
    CHECK(vt_slots_release_owner(&slots,
                                 VT_TEST_MASTER,
                                 &(vt_slot_close_ops_t){record_closed, record_hangup, &h}) == 2u,
          "two closed");
    CHECK(vt_slots_get(&slots, na) == NULL && vt_slots_get(&slots, nb) == NULL, "both freed");
    CHECK(vt_slots_get(&slots, nother) != NULL, "another master's slot stays");
    CHECK(h.count == 2u, "each shell hung up");
    CHECK(h.closed_count == 2u, "each slot reported closed");
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        CHECK(vt_slots_get(&slots, n) != NULL, "fixed slots stay");
    }
    /* The fixed slots' owner ending closes no fixed slot. */
    memset(&h, 0, sizeof(h));
    CHECK(vt_slots_release_owner(&slots,
                                 VT_TEST_OWNER,
                                 &(vt_slot_close_ops_t){record_closed, record_hangup, &h}) == 0u,
          "none");
    for (uint32_t n = 0; n < VT_FIXED_SLOTS; ++n) {
        CHECK(vt_slots_get(&slots, n) != NULL, "fixed slots survive their owner");
    }
    CHECK(vt_slots_release_owner(&slots,
                                 VT_TEST_MASTER,
                                 &(vt_slot_close_ops_t){record_closed, record_hangup, &h}) == 0u,
          "a second hangup for the same context closes nothing");
    vt_slots_destroy(&slots);
}

static void test_only_a_process_the_slot_controls_reads_or_writes_it(void) {
    /* Regression: #403. Any process could send VT_IPC_READ_REQ for a pseudo
     * slot and so become its reader before the shell did, taking the master's
     * input and leaving the shell with READER_BUSY, or register as its writer
     * and change its input mode. The spawn-pin check guarded spawns only. */
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* pty = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(pty != NULL, "open");
    if (!pty) {
        vt_slots_destroy(&slots);
        return;
    }
    vt_peer_t stranger = {1u, 1u}; /* a shell on vt-1 */
    vt_peer_t unknown = {0u, 0u};
    vt_peer_t shell = {1u, pty->number};
    CHECK(vt_slot_needs_peer(pty, 50, 1) && vt_slot_needs_peer(pty, 50, 0),
          "a pseudo slot asks who the requester is");
    CHECK(vt_slot_claim_reader(pty, 50, &stranger) == WASMOS_ERR_VT_PTY_NOT_CTTY &&
              pty->reader_ep < 0,
          "another slot's process cannot become the reader");
    CHECK(vt_slot_claim_reader(pty, 50, &unknown) == WASMOS_ERR_VT_PTY_NOT_CTTY &&
              pty->reader_ep < 0,
          "nor one the vt could not place");
    CHECK(vt_slot_register_writer(pty, 50, &stranger) == WASMOS_ERR_VT_PTY_NOT_CTTY &&
              pty->writer_ep < 0,
          "nor the writer");
    CHECK(vt_slot_claim_reader(pty, 60, &shell) == WASMOS_OK && pty->reader_ep == 60,
          "the shell becomes the reader");
    CHECK(!vt_slot_needs_peer(pty, 60, 1), "and is not asked again on every read");
    CHECK(vt_slot_claim_reader(pty, 60, &unknown) == WASMOS_OK, "its later reads are served");
    CHECK(vt_slot_register_writer(pty, 60, &shell) == WASMOS_OK && pty->writer_ep == 60,
          "and becomes the writer");
    CHECK(vt_slot_register_writer(pty, 50, &stranger) == WASMOS_ERR_VT_PTY_NOT_CTTY &&
              pty->writer_ep == 60,
          "which a stranger cannot take over");

    /* A fixed slot keeps its first-come reader and replaceable writer. */
    vt_slot_t* text = vt_slots_get(&slots, 1u);
    CHECK(text != NULL && !vt_slot_needs_peer(text, 50, 1) && !vt_slot_needs_peer(text, 50, 0),
          "a fixed slot asks nothing");
    if (text) {
        CHECK(vt_slot_claim_reader(text, 50, &unknown) == WASMOS_OK && text->reader_ep == 50,
              "a fixed slot's first reader");
        CHECK(vt_slot_claim_reader(text, 51, &unknown) == WASMOS_ERR_VT_READER_BUSY,
              "a second is busy");
        CHECK(vt_slot_register_writer(text, 52, &unknown) == WASMOS_OK &&
                  vt_slot_register_writer(text, 53, &unknown) == WASMOS_OK && text->writer_ep == 53,
              "a fixed slot's writer is replaced");
    }
    vt_slots_destroy(&slots);
}

static void test_an_input_descriptor_must_fit_its_size(void) {
    vt_pty_input_t hdr = {5u, 3u};
    const int32_t h = (int32_t)sizeof(vt_pty_input_t);
    CHECK(vt_pty_input_check(0, h + 3, &hdr) == WASMOS_OK, "header plus its bytes");
    CHECK(vt_pty_input_check(16, h + 64, &hdr) == WASMOS_OK, "a larger size is fine");
    CHECK(vt_pty_input_check(0, h + 2, &hdr) == WASMOS_ERR_VT_PTY_BAD_INPUT, "bytes past the size");
    CHECK(vt_pty_input_check(0, h - 1, NULL) == WASMOS_ERR_VT_PTY_BAD_INPUT,
          "smaller than a header");
    CHECK(vt_pty_input_check(-1, h + 3, NULL) == WASMOS_ERR_VT_PTY_BAD_INPUT, "negative offset");
    CHECK(vt_pty_input_check(INT32_MAX - 4, h + 3, NULL) == WASMOS_ERR_VT_PTY_BAD_INPUT,
          "offset plus size past int32");
    hdr.len = 0xFFFFFFFFu;
    CHECK(vt_pty_input_check(0, INT32_MAX, &hdr) == WASMOS_ERR_VT_PTY_BAD_INPUT,
          "a length no size can hold");
    hdr.len = 0u;
    CHECK(vt_pty_input_check(0, h, &hdr) == WASMOS_OK, "an empty input");
}

typedef struct {
    char echoed[64];
    uint32_t echoed_len;
    uint32_t woken_slot;
    uint32_t wakes;
} input_sink_t;

static void input_echo(void* user, vt_tty_t* tty, uint8_t ch) {
    input_sink_t* s = (input_sink_t*)user;
    (void)tty;
    if (s->echoed_len + 1u < sizeof(s->echoed)) {
        s->echoed[s->echoed_len++] = (char)ch;
        s->echoed[s->echoed_len] = '\0';
    }
}

static void input_readable(void* user, vt_tty_t* tty) {
    input_sink_t* s = (input_sink_t*)user;
    s->wakes++;
    s->woken_slot = tty->slot;
}

static void test_pseudo_input_goes_through_the_line_discipline(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    input_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    vt_ldisc_t ld = {input_echo, input_readable, 0, &sink};
    /* A shell puts its slot in cooked mode with echo (VT_IPC_SET_MODE_REQ). */
    vt_ldisc_set_mode(&slot->tty, VT_INPUT_MODE_CANONICAL | VT_INPUT_MODE_ECHO);
    vt_slot_input(&ld, slot, (const uint8_t*)"pwd", 3u);
    CHECK(strcmp(sink.echoed, "pwd") == 0 && sink.wakes == 0u, "echoed, not yet readable");
    vt_slot_input(&ld, slot, (const uint8_t*)"\r", 1u);
    CHECK(strcmp(sink.echoed, "pwd\n") == 0, "Enter echoes a newline");
    CHECK(sink.wakes == 1u && sink.woken_slot == slot->number, "the slot's reader is woken");
    char line[8] = {0};
    uint32_t n = 0;
    uint8_t ch = 0;
    while (n + 1u < sizeof(line) && vt_ldisc_pop(&slot->tty, &ch) == 0) {
        line[n++] = (char)ch;
    }
    CHECK(strcmp(line, "pwd\n") == 0, "the line is queued for the reader");
    vt_slots_destroy(&slots);
}

/* Put an input descriptor for `slot` with `len` bytes of `fill` at offset 0
 * of `buffer`; returns the size to send it with. */
static int32_t fake_put_input(int32_t buffer, uint32_t slot, uint32_t len, uint8_t fill) {
    fake_buffer_t* b = fake_reset(buffer, 4096u);
    vt_pty_input_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.slot = slot;
    hdr.len = len;
    memcpy(b->bytes, &hdr, sizeof(hdr));
    memset(b->bytes + sizeof(hdr), fill, len);
    return (int32_t)(sizeof(hdr) + len);
}

static uint32_t queued_bytes(vt_slot_t* slot) {
    uint32_t n = 0;
    uint8_t ch = 0;
    while (vt_ldisc_pop(&slot->tty, &ch) == 0) {
        n++;
    }
    return n;
}

static void test_a_request_whose_read_fails_feeds_nothing(void) {
    /* Regression: #404. The vt read a master's input in 64-byte chunks and fed
     * each to the line discipline before reading the next; a read that failed
     * after the first chunk answered PTY_BAD_INPUT without the count already
     * fed, so the master could not know a prefix -- possibly a whole command
     * line -- had been typed, and a retry typed it twice. */
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    vt_ldisc_t ld = {NULL, NULL, NULL, NULL};
    int32_t size = fake_put_input(1, slot->number, 200u, (uint8_t)'a');
    /* The buffer ends 100 bytes into the 200 the descriptor announces. */
    g_fake[0].size = (uint32_t)sizeof(vt_pty_input_t) + 100u;
    uint32_t taken = 99u;
    CHECK(vt_slots_pty_input(&slots, &ld, VT_TEST_MASTER, 1, 0, size, &taken) ==
              WASMOS_ERR_VT_PTY_BAD_INPUT,
          "a failed read refuses the request");
    CHECK(taken == 0u, "and takes nothing");
    CHECK(queued_bytes(slot) == 0u, "no byte reached the slot");

    size = fake_put_input(1, slot->number, 200u, (uint8_t)'b');
    CHECK(vt_slots_pty_input(&slots, &ld, VT_TEST_MASTER, 1, 0, size, &taken) == WASMOS_OK &&
              taken == 200u,
          "a readable request is taken whole");
    CHECK(queued_bytes(slot) == 200u, "and fed");

    size = fake_put_input(1, slot->number, VT_PTY_INPUT_MAX + 50u, (uint8_t)'c');
    CHECK(vt_slots_pty_input(&slots, &ld, VT_TEST_MASTER, 1, 0, size, &taken) == WASMOS_OK &&
              taken == VT_PTY_INPUT_MAX,
          "a longer one is taken up to the bound");
    vt_slots_destroy(&slots);
}

/* Initialise a ring of `capacity` data bytes in `buffer`, lent READ|WRITE by
 * `lender`, as its consumer does; `consumer` is the consumer's handle. */
static void fake_put_ring(int32_t buffer, uint32_t lender, uint32_t capacity,
                          wasmos_ringbuf_t* consumer) {
    fake_buffer_t* b = fake_reset(buffer, wasmos_ringbuf_bytes_for(capacity));
    b->lender = lender;
    CHECK(wasmos_ringbuf_init(consumer, b->bytes, b->size, capacity) == 0, "ring init");
}

/* Put a stream descriptor for `slot` at offset 0 of `buffer`, naming ring
 * buffer `ring` of `capacity` data bytes and `doorbell`; returns the size to
 * send it with. */
static int32_t fake_put_stream(int32_t buffer, uint32_t slot, int32_t ring, uint32_t capacity,
                               int32_t doorbell) {
    fake_buffer_t* b = fake_reset(buffer, 4096u);
    vt_pty_stream_t desc = {
        VT_PTY_STREAM_VERSION, slot, ring, wasmos_ringbuf_bytes_for(capacity), doorbell};
    memcpy(b->bytes, &desc, sizeof(desc));
    return (int32_t)sizeof(desc);
}

/* Change one field of the stream descriptor in `buffer`. */
static void fake_patch_stream(int32_t buffer, size_t field, uint32_t value) {
    memcpy(g_fake[buffer - 1].bytes + field, &value, sizeof(value));
}

static int32_t fake_put_winsize(int32_t buffer, uint32_t slot, uint16_t cols, uint16_t rows) {
    fake_buffer_t* b = fake_reset(buffer, 4096u);
    vt_pty_winsize_t desc = {slot, cols, rows};
    memcpy(b->bytes, &desc, sizeof(desc));
    return (int32_t)sizeof(desc);
}

/* Read everything waiting in `consumer` into `out` (at most `cap` bytes),
 * answering a wait for room as a master does: by ringing the vt, which flushes
 * the backlogs. Returns the bytes read. */
static uint32_t drain_ring(vt_slots_t* slots, wasmos_ringbuf_t* consumer, uint8_t* out,
                           uint32_t cap) {
    uint32_t total = 0u;
    for (;;) {
        uint32_t n = wasmos_ringbuf_read(consumer, out + total, cap - total);
        total += n;
        if (n == 0u) {
            if (!wasmos_ringbuf_space_waiter(consumer)) {
                return total;
            }
            vt_slots_pty_space(slots);
        }
    }
}

/* Open a pseudo slot for VT_TEST_MASTER with a ring of `capacity` in buffer 2
 * attached through a descriptor in buffer 1, doorbell 40. */
static vt_slot_t* open_streamed(vt_slots_t* slots, uint32_t capacity, wasmos_ringbuf_t* consumer) {
    init_fixed(slots);
    vt_slot_t* slot = vt_slots_open_pseudo(slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        return NULL;
    }
    fake_put_ring(2, VT_TEST_MASTER, capacity, consumer);
    int32_t size = fake_put_stream(1, slot->number, 2, capacity, 40);
    CHECK(vt_slots_pty_stream(slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "attach");
    return slot;
}

static void test_a_master_cannot_use_another_masters_buffer(void) {
    /* Regression: #402. The vt checked only its own grant on the buffer a
     * request named, and it holds a grant from every master, so master B
     * could attach master A's grid buffer to B's slot and overwrite A's grid
     * with every FETCH, or have the vt read A's input buffer into B's slot. */
    const uint32_t rw = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* a = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* b = vt_slots_open_pseudo(&slots, VT_TEST_OTHER, NULL);
    CHECK(a != NULL && b != NULL, "open");
    if (!a || !b) {
        vt_slots_destroy(&slots);
        return;
    }
    /* A's ring in buffer 2; B's descriptors in buffer 1, naming B's doorbell. */
    wasmos_ringbuf_t consumer;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    int32_t size = fake_put_stream(1, b->number, 2, 1024u, FAKE_OTHERS_BELL);
    g_fake[0].lender = VT_TEST_OTHER;
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_OTHER, 1, 0, size) == WASMOS_ERR_VT_PTY_BAD_STREAM,
          "B cannot attach A's ring");
    CHECK(b->pty_ring_borrow < 0 && !b->stream.attached, "B's slot has no stream");
    g_fake[1].lender = VT_TEST_OTHER;
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_OTHER, 1, 0, size) == WASMOS_OK,
          "B attaches its own");
    size = fake_put_winsize(1, b->number, 100u, 30u);
    g_fake[0].lender = VT_TEST_MASTER;
    uint32_t number = 0;
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_OTHER, 1, 0, size, &number) ==
              WASMOS_ERR_VT_PTY_NOT_LENT,
          "B cannot set its size from A's buffer");
    CHECK(b->tty.cols == VT_COLS_DEFAULT, "B's size is unchanged");
    (void)rw;

    size = fake_put_input(3, b->number, 4u, (uint8_t)'x');
    g_fake[2].lender = VT_TEST_MASTER;
    vt_ldisc_t ld = {NULL, NULL, NULL, NULL};
    uint32_t taken = 99u;
    CHECK(vt_slots_pty_input(&slots, &ld, VT_TEST_OTHER, 3, 0, size, &taken) ==
              WASMOS_ERR_VT_PTY_NOT_LENT,
          "B cannot type from A's input buffer");
    CHECK(taken == 0u && queued_bytes(b) == 0u, "nothing reached B's slot");
    g_fake[2].lender = VT_TEST_OTHER;
    CHECK(vt_slots_pty_input(&slots, &ld, VT_TEST_OTHER, 3, 0, size, &taken) == WASMOS_OK &&
              taken == 4u,
          "B types from its own");
    vt_slots_destroy(&slots);
}

static void test_a_stream_is_attached_from_a_valid_descriptor_only(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* other = vt_slots_open_pseudo(&slots, VT_TEST_OTHER, NULL);
    CHECK(slot != NULL && other != NULL, "open");
    if (!slot || !other) {
        vt_slots_destroy(&slots);
        return;
    }
    CHECK(!slot->stream.attached && slot->pty_ring_borrow < 0, "no stream at open");
    wasmos_ringbuf_t consumer;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    int32_t size = fake_put_stream(1, slot->number, 2, 1024u, 40);
    const int bad = WASMOS_ERR_VT_PTY_BAD_STREAM;

    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size - 1) == bad, "short descriptor");
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, -4, size) == bad, "negative offset");
    g_fake[0].lender = VT_TEST_OTHER;
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_NOT_LENT,
          "descriptor buffer lent by another");
    g_fake[0].lender = VT_TEST_MASTER;
    fake_patch_stream(1, offsetof(vt_pty_stream_t, slot), other->number);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_NOT_OWNER,
          "another master's slot");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, slot), slot->number);
    fake_patch_stream(1, offsetof(vt_pty_stream_t, version), VT_PTY_STREAM_VERSION + 1u);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "unknown version");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, version), VT_PTY_STREAM_VERSION);
    fake_patch_stream(1, offsetof(vt_pty_stream_t, ring_bytes), VT_PTY_RING_MIN_BYTES - 1u);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "ring too small");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, ring_bytes), VT_PTY_RING_MAX_BYTES + 1u);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "ring too large");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, ring_bytes), wasmos_ringbuf_bytes_for(2048u));
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad,
          "a ring larger than its buffer");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, ring_bytes), wasmos_ringbuf_bytes_for(1024u));
    g_fake[1].rights = WASMOS_BUFFER_GRANT_READ;
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "ring lent READ only");
    g_fake[1].rights = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    g_fake[1].lender = VT_TEST_OTHER;
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "another master's ring");
    g_fake[1].lender = VT_TEST_MASTER;
    fake_patch_stream(1, offsetof(vt_pty_stream_t, doorbell), FAKE_DEAD_BELL);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad,
          "a doorbell the vt cannot ring");
    CHECK(g_log.unmaps == 1u && g_log.unmapped[0] == FAKE_BORROW_BASE + 2,
          "the ring mapped for it is unmapped again");
    fake_patch_stream(1, offsetof(vt_pty_stream_t, doorbell), 40u);
    memset(g_fake[1].bytes, 0, 64u);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == bad, "no ring in the buffer");
    CHECK(!slot->stream.attached && slot->pty_ring_borrow < 0, "every refusal leaves no stream");
    CHECK(g_log.rings == 0u, "and rings nothing");

    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "a valid one");
    CHECK(slot->stream.attached && slot->pty_ring_borrow == FAKE_BORROW_BASE + 2 &&
              slot->pty_doorbell == 40,
          "is the slot's stream");
    CHECK(g_log.rings == 1u && g_log.rung[0] == 40, "its doorbell rung once, proving the grant");
    vt_slots_destroy(&slots);
}

static void test_output_reaches_the_ring_as_bytes(void) {
    vt_slots_t slots;
    wasmos_ringbuf_t consumer;
    vt_slot_t* slot = open_streamed(&slots, 1024u, &consumer);
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    uint32_t rings = g_log.rings;
    const char* out = "ls\nok\n\x1b[31mred\x1b[0m";
    vt_slots_pty_output(&slots, slot, (const uint8_t*)out, (uint32_t)strlen(out));
    char got[64] = {0};
    uint32_t n = wasmos_ringbuf_read(&consumer, got, sizeof(got) - 1u);
    CHECK(n == strlen("ls\r\nok\r\n\x1b[31mred\x1b[0m") &&
              strcmp(got, "ls\r\nok\r\n\x1b[31mred\x1b[0m") == 0,
          "unparsed, each newline as CR LF");
    CHECK(g_log.rings == rings + 1u && g_log.rung[rings] == 40, "the master's doorbell rang");
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"", 0u);
    CHECK(g_log.rings == rings + 1u, "nothing written, nothing rung");
    vt_slots_destroy(&slots);
}

static void test_output_before_the_ring_waits_for_it(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"early\n", 6u);
    CHECK(g_log.rings == 0u && vt_stream_pending(&slot->stream) == 7u, "kept, nobody rung");
    wasmos_ringbuf_t consumer;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    int32_t size = fake_put_stream(1, slot->number, 2, 1024u, 40);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "attach");
    char got[16] = {0};
    CHECK(wasmos_ringbuf_read(&consumer, got, sizeof(got) - 1u) == 7u &&
              strcmp(got, "early\r\n") == 0,
          "it reaches the ring once attached");
    CHECK(g_log.rings == 2u, "the proof ring, then the ring for the bytes");
    vt_slots_destroy(&slots);
}

static void test_a_burst_through_a_full_ring_arrives_whole(void) {
    /* 200 KiB through a 1 KiB ring whose master drains only every fourth
     * write: the ring fills again and again, and every byte still arrives,
     * in order. */
    enum { BURST = 200u * 1024u, STEP = 1000u };
    static uint8_t got[BURST];
    vt_slots_t slots;
    wasmos_ringbuf_t consumer;
    vt_slot_t* slot = open_streamed(&slots, 1024u, &consumer);
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    uint8_t chunk[STEP];
    uint32_t sent = 0u;
    uint32_t received = 0u;
    uint32_t most_waiting = 0u;
    for (uint32_t step = 0; sent < BURST; ++step) {
        uint32_t n = BURST - sent < STEP ? BURST - sent : STEP;
        for (uint32_t i = 0; i < n; ++i) {
            chunk[i] = (uint8_t)('a' + (sent + i) % 26u);
        }
        vt_slots_pty_output(&slots, slot, chunk, n);
        sent += n;
        uint32_t waiting = vt_stream_pending(&slot->stream);
        most_waiting = waiting > most_waiting ? waiting : most_waiting;
        if (step % 4u == 3u) {
            received += drain_ring(&slots, &consumer, got + received, BURST - received);
        }
    }
    received += drain_ring(&slots, &consumer, got + received, BURST - received);
    CHECK(most_waiting > 1024u, "the ring was full and output waited");
    CHECK(received == BURST, "every byte arrived");
    int in_order = 1;
    for (uint32_t i = 0; i < received; ++i) {
        if (got[i] != (uint8_t)('a' + i % 26u)) {
            in_order = 0;
            break;
        }
    }
    CHECK(in_order, "in order");
    CHECK(!(wasmos_ringbuf_flags(&consumer) & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED),
          "nothing dropped");
    vt_slots_destroy(&slots);
}

static void test_output_past_the_backlog_is_dropped_and_reported(void) {
    enum { RING = 1024u, LOST = 5000u };
    static uint8_t got[VT_PTY_BACKLOG_MAX + 4096u];
    static uint8_t burst[RING + VT_PTY_BACKLOG_MAX + LOST];
    vt_slots_t slots;
    wasmos_ringbuf_t consumer;
    vt_slot_t* slot = open_streamed(&slots, RING, &consumer);
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    memset(burst, 'x', sizeof(burst));
    vt_slots_pty_output(&slots, slot, burst, (uint32_t)sizeof(burst));
    CHECK(wasmos_ringbuf_flags(&consumer) & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED,
          "the overflow flag is raised");
    CHECK(vt_stream_pending(&slot->stream) == VT_PTY_BACKLOG_MAX, "the backlog is full");
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"late", 4u);
    CHECK(vt_stream_pending(&slot->stream) == VT_PTY_BACKLOG_MAX,
          "output after a loss is lost too, until it is reported");
    uint32_t n = drain_ring(&slots, &consumer, got, (uint32_t)sizeof(got));
    const char* report = "\r\n[vt: 5004 bytes of output dropped]\r\n";
    uint32_t report_len = (uint32_t)strlen(report);
    CHECK(n == RING + VT_PTY_BACKLOG_MAX + report_len, "what fit, then the report");
    CHECK(n >= report_len && memcmp(got + n - report_len, report, report_len) == 0,
          "the report names every byte lost");
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"after\n", 6u);
    char tail[16] = {0};
    CHECK(wasmos_ringbuf_read(&consumer, tail, sizeof(tail) - 1u) == 7u &&
              strcmp(tail, "after\r\n") == 0,
          "output flows again once reported");
    vt_slots_destroy(&slots);
}

static void test_reattaching_and_closing_unmap_the_ring(void) {
    vt_slots_t slots;
    wasmos_ringbuf_t consumer;
    vt_slot_t* slot = open_streamed(&slots, 1024u, &consumer);
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    int32_t size = fake_put_stream(1, slot->number, 2, 1024u, 40);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK &&
              g_log.unmaps == 0u,
          "the same ring again keeps its window");
    wasmos_ringbuf_t second;
    fake_put_ring(3, VT_TEST_MASTER, 2048u, &second);
    size = fake_put_stream(1, slot->number, 3, 2048u, 41);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "a new ring");
    CHECK(g_log.unmaps == 1u && g_log.unmapped[0] == FAKE_BORROW_BASE + 2, "the old one unmapped");
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"x", 1u);
    CHECK(wasmos_ringbuf_used(&second) == 1u && wasmos_ringbuf_used(&consumer) == 0u,
          "output goes to the new ring");
    CHECK(g_log.rung[g_log.rings - 1u] == 41, "and rings its doorbell");
    vt_slots_close_pseudo(&slots, slot, NULL);
    CHECK(g_log.unmaps == 2u && g_log.unmapped[1] == FAKE_BORROW_BASE + 3,
          "closing unmaps the ring");
    vt_slots_destroy(&slots);
}

/* A borrower holds one borrow per buffer, so two slots naming one ring would
 * share its borrow and window, and the first to let go would unmap the window
 * the other still writes into. One ring serves one stream: a second slot
 * naming it is refused and the window stays with the first, through every
 * refusal and the second slot's close. */
static void test_a_ring_serves_one_stream_only(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* a = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* b = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(a != NULL && b != NULL, "open");
    if (!a || !b) {
        vt_slots_destroy(&slots);
        return;
    }
    wasmos_ringbuf_t ring_a;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &ring_a);
    int32_t size = fake_put_stream(1, a->number, 2, 1024u, 40);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "A attaches");
    size = fake_put_stream(1, b->number, 2, 1024u, 41);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_BAD_STREAM,
          "B naming A's ring is refused");
    CHECK(!b->stream.attached && b->pty_ring_borrow < 0, "B has no stream");
    size = fake_put_stream(1, a->number, 2, 1024u, FAKE_DEAD_BELL);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_BAD_STREAM,
          "A again with a doorbell the vt cannot ring");
    CHECK(g_log.unmaps == 0u, "no refusal unmaps the window A holds");
    vt_slots_close_pseudo(&slots, b, NULL);
    CHECK(g_log.unmaps == 0u, "nor does closing B");
    vt_slots_pty_output(&slots, a, (const uint8_t*)"a", 1u);
    CHECK(wasmos_ringbuf_used(&ring_a) == 1u, "A's output still reaches its ring");

    b = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    wasmos_ringbuf_t ring_b;
    fake_put_ring(3, VT_TEST_MASTER, 1024u, &ring_b);
    size = fake_put_stream(1, b ? b->number : 0u, 3, 1024u, 41);
    CHECK(b && vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK,
          "B attaches a ring of its own");
    vt_slots_close_pseudo(&slots, a, NULL);
    CHECK(g_log.unmaps == 1u && g_log.unmapped[0] == FAKE_BORROW_BASE + 2,
          "closing A unmaps A's ring only");
    if (b) {
        vt_slots_pty_output(&slots, b, (const uint8_t*)"b", 1u);
    }
    CHECK(wasmos_ringbuf_used(&ring_b) == 1u, "B's output reaches B's ring");
    vt_slots_destroy(&slots);
    CHECK(g_log.unmaps == 2u && g_log.unmapped[1] == FAKE_BORROW_BASE + 3, "and B's at the end");
}

/* The doorbell the vt rings for a slot is the master's own: an endpoint of
 * another master or of the vt itself is refused before anything is mapped. */
static void test_a_streams_doorbell_is_the_masters_own(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    wasmos_ringbuf_t consumer;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    int32_t size = fake_put_stream(1, slot->number, 2, 1024u, FAKE_OTHERS_BELL);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_BAD_STREAM,
          "another master's endpoint");
    size = fake_put_stream(1, slot->number, 2, 1024u, FAKE_VT_BELL);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_ERR_VT_PTY_BAD_STREAM,
          "the vt's own endpoint");
    CHECK(!slot->stream.attached && g_log.rings == 0u && g_log.unmaps == 0u,
          "no stream, nothing rung");
    vt_slots_destroy(&slots);
}

/* A ring's buffer holds the ring and at most the rest of its last page: the
 * vt maps the whole object, and its window is never given back to the heap,
 * so a small ring in a large buffer would take the vt's memory. */
static void test_a_rings_buffer_holds_the_ring_and_no_more(void) {
    const uint32_t small = wasmos_ringbuf_bytes_for(1024u);
    CHECK(vt_pty_ring_object_fits(VT_PTY_PAGE_BYTES * 1u, small), "one page for a small ring");
    CHECK(vt_pty_ring_object_fits(VT_PTY_PAGE_BYTES, VT_PTY_PAGE_BYTES), "an exact page");
    CHECK(vt_pty_ring_object_fits(2u * VT_PTY_PAGE_BYTES, VT_PTY_PAGE_BYTES + 1u),
          "the rest of the last page");
    CHECK(!vt_pty_ring_object_fits(small - 1u, small), "a buffer shorter than its ring");
    CHECK(!vt_pty_ring_object_fits(2u * VT_PTY_PAGE_BYTES, small), "a page past the ring");
    CHECK(!vt_pty_ring_object_fits(16u * 1024u * 1024u, small), "a small ring in 16 MiB");
    const uint32_t max_object =
        (VT_PTY_RING_MAX_BYTES + VT_PTY_PAGE_BYTES - 1u) & ~(VT_PTY_PAGE_BYTES - 1u);
    CHECK(vt_pty_ring_object_fits(max_object, VT_PTY_RING_MAX_BYTES), "the largest ring");
}

/* Output lost before a ring is attached still raises the ring's overflow flag,
 * when the ring arrives. */
static void test_a_loss_before_the_ring_raises_its_flag_at_attach(void) {
    static uint8_t burst[VT_PTY_BACKLOG_MAX + 10u];
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    CHECK(slot != NULL, "open");
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    memset(burst, 'x', sizeof(burst));
    vt_slots_pty_output(&slots, slot, burst, (uint32_t)sizeof(burst));
    wasmos_ringbuf_t consumer;
    fake_put_ring(2, VT_TEST_MASTER, 1024u, &consumer);
    int32_t size = fake_put_stream(1, slot->number, 2, 1024u, 40);
    CHECK(vt_slots_pty_stream(&slots, VT_TEST_MASTER, 1, 0, size) == WASMOS_OK, "attach");
    CHECK(wasmos_ringbuf_flags(&consumer) & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED,
          "the overflow flag is raised");
    vt_slots_destroy(&slots);
}

/* The report counts the bytes the program wrote, not the CR the vt would
 * have added before each of its newlines. */
static void test_the_drop_report_counts_the_programs_bytes(void) {
    enum { RING = 1024u };
    static uint8_t got[VT_PTY_BACKLOG_MAX + 4096u];
    static uint8_t fill[RING + VT_PTY_BACKLOG_MAX];
    vt_slots_t slots;
    wasmos_ringbuf_t consumer;
    vt_slot_t* slot = open_streamed(&slots, RING, &consumer);
    if (!slot) {
        vt_slots_destroy(&slots);
        return;
    }
    memset(fill, 'x', sizeof(fill));
    vt_slots_pty_output(&slots, slot, fill, (uint32_t)sizeof(fill));
    vt_slots_pty_output(&slots, slot, (const uint8_t*)"ab\ncd\n", 6u);
    uint32_t n = drain_ring(&slots, &consumer, got, (uint32_t)sizeof(got));
    const char* report = "\r\n[vt: 6 bytes of output dropped]\r\n";
    uint32_t report_len = (uint32_t)strlen(report);
    CHECK(n == sizeof(fill) + report_len && memcmp(got + n - report_len, report, report_len) == 0,
          "six bytes written, six reported");
    vt_slots_destroy(&slots);
}

static void test_the_window_size_is_set_by_its_owner_within_bounds(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_slot_t* slot = vt_slots_open_pseudo(&slots, VT_TEST_MASTER, NULL);
    vt_slot_t* other = vt_slots_open_pseudo(&slots, VT_TEST_OTHER, NULL);
    CHECK(slot != NULL && other != NULL, "open");
    if (!slot || !other) {
        vt_slots_destroy(&slots);
        return;
    }
    CHECK(slot->tty.cols == VT_COLS_DEFAULT && slot->tty.rows == VT_ROWS_DEFAULT,
          "the default until the master sets one");
    uint32_t number = 0;
    int32_t size = fake_put_winsize(1, slot->number, 100u, 30u);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == WASMOS_OK &&
              number == slot->number,
          "set");
    uint16_t cols = 0;
    uint16_t rows = 0;
    CHECK(vt_slot_winsize(slot, &cols, &rows) == WASMOS_OK && cols == 100u && rows == 30u,
          "the slot's size");
    vt_slot_t* text = vt_slots_get(&slots, 1u);
    CHECK(text && vt_slot_winsize(text, &cols, &rows) == WASMOS_OK && cols == text->tty.cols &&
              rows == text->tty.rows,
          "a text slot's is its geometry");
    CHECK(vt_slot_winsize(vt_slots_get(&slots, 0u), &cols, &rows) ==
              WASMOS_ERR_VT_NO_TTY_FOR_SOURCE,
          "the GUI slot has none");
    const int bad = WASMOS_ERR_VT_PTY_BAD_WINSIZE;
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size - 1, &number) == bad,
          "short descriptor");
    size = fake_put_winsize(1, slot->number, 0u, 30u);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == bad, "no columns");
    size = fake_put_winsize(1, slot->number, 100u, 0u);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == bad, "no rows");
    size = fake_put_winsize(1, slot->number, (uint16_t)(VT_PTY_MAX_COLS + 1u), 30u);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == bad, "too wide");
    size = fake_put_winsize(1, slot->number, 100u, (uint16_t)(VT_PTY_MAX_ROWS + 1u));
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == bad, "too tall");
    size = fake_put_winsize(1, other->number, 50u, 20u);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) ==
              WASMOS_ERR_VT_PTY_NOT_OWNER,
          "another master's slot");
    CHECK(slot->tty.cols == 100u && slot->tty.rows == 30u && other->tty.cols == VT_COLS_DEFAULT,
          "every refusal changes nothing");
    size = fake_put_winsize(1, slot->number, (uint16_t)VT_PTY_MAX_COLS, (uint16_t)VT_PTY_MAX_ROWS);
    CHECK(vt_slots_pty_winsize(&slots, VT_TEST_MASTER, 1, 0, size, &number) == WASMOS_OK &&
              slot->tty.cols == VT_PTY_MAX_COLS && slot->tty.rows == VT_PTY_MAX_ROWS,
          "the largest size");
    vt_slots_destroy(&slots);
}

int main(void) {
    test_the_fixed_slots_exist_under_their_numbers();
    test_a_slot_starts_reset();
    test_reset_clears_state_but_keeps_grid_and_registration();
    test_slots_grow_past_the_fixed_ones();
    test_a_freed_number_is_not_handed_out_again();
    test_a_wrapped_counter_skips_the_live_slots();
    test_a_slot_is_found_by_its_reader_or_writer();
    test_a_walk_survives_freeing_the_current_slot();
    test_the_fixed_slots_have_their_kinds();
    test_a_pseudo_slot_cannot_become_visible();
    test_only_a_text_slot_binds_to_serial();
    test_the_vt_starts_a_shell_only_on_an_empty_text_slot();
    test_a_slot_starts_at_the_default_geometry();
    test_a_smaller_regrid_keeps_the_rows_with_the_cursor();
    test_a_wider_regrid_blanks_the_new_columns();
    test_a_regrid_out_of_range_changes_nothing();
    test_a_framebuffer_change_leaves_a_pseudo_slot_alone();
    test_an_ipc_word_names_any_32_bit_slot();
    test_a_master_opens_a_pseudo_slot_it_owns();
    test_a_pseudo_request_is_refused_unless_it_names_an_owned_pseudo_slot();
    test_a_master_holds_at_most_its_quota();
    test_the_masters_together_hold_at_most_the_vt_wide_limit();
    test_a_locally_echoed_key_marks_the_slot_for_drawing();
    test_the_fixed_slots_do_not_count_against_a_master();
    test_closing_frees_the_slot_and_hangs_up_reader_and_writer();
    test_a_shell_that_reads_and_writes_is_hung_up_once();
    test_a_masters_end_closes_only_its_pseudo_slots();
    test_only_a_process_the_slot_controls_reads_or_writes_it();
    test_an_input_descriptor_must_fit_its_size();
    test_pseudo_input_goes_through_the_line_discipline();
    test_a_request_whose_read_fails_feeds_nothing();
    test_a_master_cannot_use_another_masters_buffer();
    test_a_stream_is_attached_from_a_valid_descriptor_only();
    test_output_reaches_the_ring_as_bytes();
    test_output_before_the_ring_waits_for_it();
    test_a_burst_through_a_full_ring_arrives_whole();
    test_output_past_the_backlog_is_dropped_and_reported();
    test_reattaching_and_closing_unmap_the_ring();
    test_a_ring_serves_one_stream_only();
    test_a_streams_doorbell_is_the_masters_own();
    test_a_rings_buffer_holds_the_ring_and_no_more();
    test_a_loss_before_the_ring_raises_its_flag_at_attach();
    test_the_drop_report_counts_the_programs_bytes();
    test_the_window_size_is_set_by_its_owner_within_bounds();
    if (g_failures != 0) {
        printf("test_vt_slots: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_slots: ok\n");
    return 0;
}
