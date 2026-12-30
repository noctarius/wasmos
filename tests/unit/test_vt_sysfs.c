/* test_vt_sysfs.c - the vt's /sys/tty subtree (src/services/vt/vt_sysfs.c).
 *
 * vt registers tty/ with `visible` and `serial`, then one directory per live
 * slot, named by its number and attached by its path tty/<n> so each slot is
 * a REGISTER of its own (docs/architecture/40-sysfs.md, "`tty/`"). A slot's
 * directory holds kind, cols, rows, mode and shell -- the GUI slot's no cols
 * or rows, as it has no text grid -- and a pseudo slot's also owner. Every
 * token is distinct, and a slot's tokens carry its number, which is never
 * given to another slot.
 *
 * Every leaf is rendered from the slot table as it is read: one line ending
 * in '\n'. `kind` is gui, text or pseudo; `cols` and `rows` the slot's
 * geometry; `mode` "cooked"/"raw" with ", echo on"/", echo off"; `shell` the
 * pid owning the slot's reader endpoint, 0 when it has none or the endpoint
 * is gone; `owner` the pid that opened a pseudo slot. A token of a closed
 * slot, of a directory, of the /dev/tty stream, `owner` of a fixed slot, or
 * `cols`/`rows` of the GUI slot renders "node gone"; a buffer too small for
 * the line is refused.
 *
 * vt_sysfs.c is linked with vt_slots.c and its dependencies, as test_vt_slots
 * is.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_ldisc.h"
#include "vt_slots.h"
#include "vt_sysfs.h"
#include "wasmos/api.h"
#include "wasmos_constants.h"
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
#define MASTER_CONTEXT 21u

/* --------------------------------------------------- recorded registration */

typedef struct {
    uint64_t parent;
    uint64_t token;
    uint8_t kind;
    char name[32];
} entry_t;

typedef struct {
    entry_t e[128];
    uint32_t n;
} log_t;

static int32_t record_add(void* user, uint64_t parent, uint64_t token, uint8_t kind,
                          const char* name) {
    log_t* log = (log_t*)user;
    if (log->n >= sizeof(log->e) / sizeof(log->e[0])) {
        return WASMOS_NOMEM;
    }
    entry_t* e = &log->e[log->n++];
    e->parent = parent;
    e->token = token;
    e->kind = kind;
    (void)snprintf(e->name, sizeof(e->name), "%s", name);
    return 0;
}

static const entry_t* find_token(const log_t* log, uint64_t token) {
    for (uint32_t i = 0; i < log->n; ++i) {
        if (log->e[i].token == token) {
            return &log->e[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ fixture */

/* Endpoint e is owned by pid 1000 + e while it is live, and endpoints at or
 * above DEAD_EP are gone. */
#define DEAD_EP 500
static uint32_t fake_pid_of(void* user, int32_t endpoint) {
    (void)user;
    return endpoint >= 0 && endpoint < DEAD_EP ? 1000u + (uint32_t)endpoint : 0u;
}

static void init_fixed(vt_slots_t* slots) {
    memset(slots, 0, sizeof(*slots));
    CHECK(vt_slots_init(slots, VT_FIXED_SLOTS, VT_TEST_OWNER, NULL, NULL) == WASMOS_OK, "init");
}

static vt_sysfs_view_t view_of(vt_slots_t* slots) {
    vt_sysfs_view_t v = {slots, 1u, 1u, "us", fake_pid_of, NULL};
    return v;
}

/* Render `token` and compare with `want`; returns whether it matched. */
static int renders(const vt_sysfs_view_t* v, uint64_t token, const char* want) {
    char out[512];
    int32_t n = vt_sysfs_render(v, token, out, sizeof(out));
    if (n < 0) {
        printf("    render of %#llx failed: %d\n", (unsigned long long)token, (int)n);
        return 0;
    }
    if ((size_t)n != strlen(want) || memcmp(out, want, (size_t)n) != 0) {
        printf("    render of %#llx: '%.*s', want '%s'\n",
               (unsigned long long)token,
               (int)n,
               out,
               want);
        return 0;
    }
    return 1;
}

/* -------------------------------------------------------------------- tests */

static void test_the_tree_holds_tty_its_leaves_and_every_slot(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    int status = 0;
    vt_slot_t* pty = vt_slots_open_pseudo(&slots, MASTER_CONTEXT, &status);
    CHECK(pty != NULL, "pseudo slot");
    log_t log;
    memset(&log, 0, sizeof(log));
    vt_sysfs_add_tree(&slots, record_add, &log);

    CHECK(log.n >= 3u, "something was queued");
    CHECK(log.e[0].parent == 0u && log.e[0].kind == SYSFS_NODE_DIR &&
              strcmp(log.e[0].name, "tty") == 0 && log.e[0].token == VT_SYSFS_TOKEN_ROOT,
          "tty/ first, by its path");
    const entry_t* vis = find_token(&log, VT_SYSFS_TOKEN_VISIBLE);
    const entry_t* ser = find_token(&log, VT_SYSFS_TOKEN_SERIAL);
    CHECK(vis && vis->parent == VT_SYSFS_TOKEN_ROOT && vis->kind == SYSFS_NODE_LEAF &&
              strcmp(vis->name, "visible") == 0,
          "tty/visible");
    CHECK(ser && ser->parent == VT_SYSFS_TOKEN_ROOT && ser->kind == SYSFS_NODE_LEAF &&
              strcmp(ser->name, "serial") == 0,
          "tty/serial");
    const entry_t* km = find_token(&log, VT_SYSFS_TOKEN_KEYMAP);
    CHECK(km && km->parent == VT_SYSFS_TOKEN_ROOT && km->kind == SYSFS_NODE_LEAF &&
              strcmp(km->name, "keymap") == 0,
          "tty/keymap");

    static const char* const fixed_attrs[] = {"kind", "cols", "rows", "mode", "shell"};
    for (uint32_t n = 0; n < VT_FIXED_SLOTS + 1u; ++n) {
        uint32_t number = n < VT_FIXED_SLOTS ? n : (pty ? pty->number : 0u);
        char path[24];
        (void)snprintf(path, sizeof(path), "tty/%u", (unsigned)number);
        uint64_t dir = vt_sysfs_slot_token(number, VT_SYSFS_SLOT_DIR);
        const entry_t* d = find_token(&log, dir);
        CHECK(d && d->parent == 0u && d->kind == SYSFS_NODE_DIR && strcmp(d->name, path) == 0,
              "a slot's directory attaches by its path tty/<n>");
        for (uint32_t a = 0; a < 5u; ++a) {
            const entry_t* leaf =
                find_token(&log, vt_sysfs_slot_token(number, (vt_sysfs_attr_t)(a + 1u)));
            if (number == 0u && (a + 1u == VT_SYSFS_COLS || a + 1u == VT_SYSFS_ROWS)) {
                CHECK(leaf == NULL, "the GUI slot has no cols or rows");
                continue;
            }
            CHECK(leaf && leaf->parent == dir && leaf->kind == SYSFS_NODE_LEAF &&
                      strcmp(leaf->name, fixed_attrs[a]) == 0,
                  "every text and pseudo slot has kind cols rows mode shell");
        }
        const entry_t* owner = find_token(&log, vt_sysfs_slot_token(number, VT_SYSFS_OWNER));
        if (n < VT_FIXED_SLOTS) {
            CHECK(owner == NULL, "a fixed slot has no owner");
        } else {
            CHECK(owner && owner->parent == dir && strcmp(owner->name, "owner") == 0,
                  "a pseudo slot has an owner");
        }
    }
    /* tty/ and its 3 leaves + the GUI slot x 4 + 3 text slots x 6 + one pseudo slot x 7 */
    CHECK(log.n == 4u + 4u + 3u * 6u + 7u, "nothing else is registered");
    for (uint32_t i = 0; i < log.n; ++i) {
        CHECK(log.e[i].token != 0u, "no token is 0");
        CHECK(log.e[i].token != VT_SYSFS_TOKEN_DEV_TTY, "no token is /dev/tty's");
        for (uint32_t j = i + 1u; j < log.n; ++j) {
            CHECK(log.e[i].token != log.e[j].token, "tokens are distinct");
        }
    }
    vt_slots_destroy(&slots);
}

/* A slot added on its own -- a pseudo slot as it opens -- is the same
 * directory and attributes, and a refused directory queues nothing below. */
static int32_t refuse_add(void* user, uint64_t parent, uint64_t token, uint8_t kind,
                          const char* name) {
    log_t* log = (log_t*)user;
    (void)record_add(user, parent, token, kind, name);
    return log->n == 1u ? WASMOS_NOMEM : 0;
}

static void test_a_slot_is_added_alone_and_a_refused_directory_stops_it(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    int status = 0;
    vt_slot_t* pty = vt_slots_open_pseudo(&slots, MASTER_CONTEXT, &status);
    CHECK(pty != NULL, "pseudo slot");
    if (!pty) {
        vt_slots_destroy(&slots);
        return;
    }
    log_t log;
    memset(&log, 0, sizeof(log));
    CHECK(vt_sysfs_add_slot(pty, record_add, &log) == 0, "added");
    CHECK(log.n == 7u && log.e[0].kind == SYSFS_NODE_DIR, "directory then six attributes");
    memset(&log, 0, sizeof(log));
    CHECK(vt_sysfs_add_slot(pty, refuse_add, &log) == WASMOS_NOMEM, "the refusal is returned");
    CHECK(log.n == 1u, "nothing below a refused directory");
    vt_slots_destroy(&slots);
}

static void test_visible_and_serial_render_the_vt_globals(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_sysfs_view_t v = view_of(&slots);
    CHECK(renders(&v, VT_SYSFS_TOKEN_VISIBLE, "1\n"), "visible 1");
    CHECK(renders(&v, VT_SYSFS_TOKEN_SERIAL, "1\n"), "serial 1");
    v.visible = 0u;
    v.serial = 3u;
    CHECK(renders(&v, VT_SYSFS_TOKEN_VISIBLE, "0\n"), "visible follows a switch");
    CHECK(renders(&v, VT_SYSFS_TOKEN_SERIAL, "3\n"), "serial follows a rebind");
    vt_slots_destroy(&slots);
}

static void test_keymap_renders_the_active_layout(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_sysfs_view_t v = view_of(&slots);
    CHECK(renders(&v, VT_SYSFS_TOKEN_KEYMAP, "us\n"), "keymap us");
    v.keymap = "de-nodeadkeys";
    CHECK(renders(&v, VT_SYSFS_TOKEN_KEYMAP, "de-nodeadkeys\n"), "keymap follows a switch");
    v.keymap = "builtin";
    CHECK(renders(&v, VT_SYSFS_TOKEN_KEYMAP, "builtin\n"), "the built-in layout");
    vt_slots_destroy(&slots);
}

static void test_a_slots_leaves_render_its_live_state(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_sysfs_view_t v = view_of(&slots);
    CHECK(renders(&v, vt_sysfs_slot_token(0, VT_SYSFS_KIND), "gui\n"), "vt-0 is gui");
    char buf[64];
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(0, VT_SYSFS_COLS), buf, sizeof(buf)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "vt-0 has no cols");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(0, VT_SYSFS_ROWS), buf, sizeof(buf)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "vt-0 has no rows");
    CHECK(renders(&v, vt_sysfs_slot_token(1, VT_SYSFS_KIND), "text\n"), "vt-1 is text");
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_COLS), "80\n"), "default cols");
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_ROWS), "25\n"), "default rows");

    vt_slot_t* slot = vt_slots_get(&slots, 2u);
    CHECK(slot && vt_slot_regrid(slot, 132u, 43u) == WASMOS_OK, "regrid");
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_COLS), "132\n"), "cols follow");
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_ROWS), "43\n"), "rows follow");

    if (slot) {
        vt_ldisc_set_mode(&slot->tty, VT_INPUT_MODE_RAW);
        CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_MODE), "raw, echo off\n"), "raw");
        vt_ldisc_set_mode(&slot->tty, VT_INPUT_MODE_CANONICAL | VT_INPUT_MODE_ECHO);
        CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_MODE), "cooked, echo on\n"),
              "cooked with echo");
        vt_ldisc_set_mode(&slot->tty, VT_INPUT_MODE_ECHO);
        CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_MODE), "raw, echo on\n"),
              "raw with echo");
    }

    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_SHELL), "0\n"), "no reader: 0");
    vt_peer_t peer = {0u, 0u};
    CHECK(slot && vt_slot_claim_reader(slot, 42, &peer) == WASMOS_OK, "reader claimed");
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_SHELL), "1042\n"),
          "shell is the pid owning the reader endpoint");
    if (slot) {
        slot->reader_ep = DEAD_EP + 1;
    }
    CHECK(renders(&v, vt_sysfs_slot_token(2, VT_SYSFS_SHELL), "0\n"),
          "a reader endpoint that is gone: 0");
    vt_slots_destroy(&slots);
}

static void test_a_pseudo_slot_renders_its_owner_until_it_closes(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_sysfs_view_t v = view_of(&slots);
    int status = 0;
    vt_slot_t* pty = vt_slots_open_pseudo(&slots, MASTER_CONTEXT, &status);
    CHECK(pty != NULL, "pseudo slot");
    if (!pty) {
        vt_slots_destroy(&slots);
        return;
    }
    uint32_t number = pty->number;
    CHECK(renders(&v, vt_sysfs_slot_token(number, VT_SYSFS_OWNER), "0\n"),
          "an owner the kernel did not name renders 0");
    pty->pty_owner_pid = 77u;
    CHECK(renders(&v, vt_sysfs_slot_token(number, VT_SYSFS_KIND), "pseudo\n"), "kind pseudo");
    CHECK(renders(&v, vt_sysfs_slot_token(number, VT_SYSFS_OWNER), "77\n"), "owner pid");

    vt_slots_close_pseudo(&slots, pty, NULL);
    char out[64];
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(number, VT_SYSFS_KIND), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "a closed slot's leaf is gone");
    vt_slot_t* next = vt_slots_open_pseudo(&slots, MASTER_CONTEXT, &status);
    CHECK(next && next->number != number, "the next pseudo slot has a new number");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(number, VT_SYSFS_OWNER), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "the closed slot's token names nothing later");
    vt_slots_destroy(&slots);
}

static void test_tokens_that_name_no_leaf_are_gone(void) {
    vt_slots_t slots;
    init_fixed(&slots);
    vt_sysfs_view_t v = view_of(&slots);
    char out[64];
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(1, VT_SYSFS_OWNER), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "a text slot has no owner");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(1, VT_SYSFS_SLOT_DIR), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "a directory renders nothing");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(1, (vt_sysfs_attr_t)0x7Fu), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "an unknown attribute");
    CHECK(vt_sysfs_render(&v, VT_SYSFS_TOKEN_DEV_TTY, out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "the /dev/tty stream renders nothing");
    CHECK(vt_sysfs_render(&v, VT_SYSFS_TOKEN_ROOT, out, sizeof(out)) == WASMOS_ERR_SYSFS_NODE_GONE,
          "tty/ renders nothing");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(99, VT_SYSFS_KIND), out, sizeof(out)) ==
              WASMOS_ERR_SYSFS_NODE_GONE,
          "a slot that never existed");
    CHECK(vt_sysfs_render(&v, vt_sysfs_slot_token(1, VT_SYSFS_MODE), out, 4u) ==
              WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a line the buffer cannot hold is refused");
    vt_slots_destroy(&slots);
}

int main(void) {
    test_the_tree_holds_tty_its_leaves_and_every_slot();
    test_a_slot_is_added_alone_and_a_refused_directory_stops_it();
    test_visible_and_serial_render_the_vt_globals();
    test_keymap_renders_the_active_layout();
    test_a_slots_leaves_render_its_live_state();
    test_a_pseudo_slot_renders_its_owner_until_it_closes();
    test_tokens_that_name_no_leaf_are_gone();
    if (g_failures) {
        printf("test_vt_sysfs: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_sysfs: ok\n");
    return 0;
}
