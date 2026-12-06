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
 * vt-0 is the GUI slot and vt-1..vt-3 are text slots. A pseudo slot, which its
 * master renders, is refused as the visible slot and as the serial-bound
 * slot, each with its own code; the GUI slot cannot be serial-bound either.
 * The vt starts a shell itself only on a text slot that has none.
 *
 * vt_slots.c is linked with the shared idtable and list (src/shared) over the
 * host heap.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_slots.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define VT_TEST_OWNER 7u

static void init_fixed(vt_slots_t* slots) {
    memset(slots, 0, sizeof(*slots));
    CHECK(vt_slots_init(slots, VT_FIXED_SLOTS, VT_TEST_OWNER) == WASMOS_OK, "init");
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
        CHECK(slot->tty.fg == 15 && slot->tty.bg == 0 && slot->tty.attr == 0, "colours");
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
                if (c->ch != 0 || c->fg != 15 || c->bg != 0 || c->attr != 0) {
                    blank = 0;
                    break;
                }
            }
            CHECK(blank, "every cell blank white-on-black");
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
        slot->tty.fg = 3;
        slot->tty.cursor_row = 9;
        slot->tty.input_q_tail = 5;
        cells[0].ch = 'x';
        vt_slot_reset(slot);
        CHECK(slot->tty.cells == cells, "grid kept");
        CHECK(cells[0].ch == 0 && cells[0].fg == 15, "grid blanked");
        CHECK(slot->tty.fg == 15 && slot->tty.cursor_row == 0, "tty reset");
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
    if (g_failures != 0) {
        printf("test_vt_slots: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_slots: ok\n");
    return 0;
}
