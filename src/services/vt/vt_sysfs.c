/* vt_sysfs.c - the vt's nodes in sysfs (vt_sysfs.h). */
#include "vt_sysfs.h"

#include <stdio.h>

#include "wasmos/api.h"
#include "wasmos_constants.h"

uint64_t vt_sysfs_slot_token(uint32_t number, vt_sysfs_attr_t attr) {
    return ((uint64_t)VT_SYSFS_GROUP_SLOT << 56) | ((uint64_t)number << 8) |
           (uint64_t)((uint32_t)attr & 0xFFu);
}

static const char* const k_attr_names[] = {0, "kind", "cols", "rows", "mode", "shell", "owner"};

int32_t vt_sysfs_add_slot(const vt_slot_t* slot, vt_sysfs_add_fn add, void* user) {
    char path[24];
    uint64_t self = vt_sysfs_slot_token(slot->number, VT_SYSFS_SLOT_DIR);
    (void)snprintf(path, sizeof(path), "tty/%u", (unsigned)slot->number);
    int32_t rc = add(user, 0, self, SYSFS_NODE_DIR, path);
    if (rc != 0) {
        return rc;
    }
    vt_sysfs_attr_t last = slot->kind == VT_SLOT_PSEUDO ? VT_SYSFS_OWNER : VT_SYSFS_SHELL;
    for (uint32_t a = VT_SYSFS_KIND; a <= (uint32_t)last; ++a) {
        if (slot->kind == VT_SLOT_GUI && (a == VT_SYSFS_COLS || a == VT_SYSFS_ROWS)) {
            continue;
        }
        (void)add(user,
                  self,
                  vt_sysfs_slot_token(slot->number, (vt_sysfs_attr_t)a),
                  SYSFS_NODE_LEAF,
                  k_attr_names[a]);
    }
    return 0;
}

void vt_sysfs_add_tree(vt_slots_t* slots, vt_sysfs_add_fn add, void* user) {
    list_iter_t it;
    if (add(user, 0, VT_SYSFS_TOKEN_ROOT, SYSFS_NODE_DIR, "tty") != 0) {
        return;
    }
    (void)add(user, VT_SYSFS_TOKEN_ROOT, VT_SYSFS_TOKEN_VISIBLE, SYSFS_NODE_LEAF, "visible");
    (void)add(user, VT_SYSFS_TOKEN_ROOT, VT_SYSFS_TOKEN_SERIAL, SYSFS_NODE_LEAF, "serial");
    for (vt_slot_t* slot = vt_slots_first(slots, &it); slot; slot = vt_slots_next(&it)) {
        (void)vt_sysfs_add_slot(slot, add, user);
    }
}

static const char* kind_name(vt_slot_kind_t kind) {
    switch (kind) {
    case VT_SLOT_GUI:
        return "gui";
    case VT_SLOT_TEXT:
        return "text";
    case VT_SLOT_PSEUDO:
        return "pseudo";
    }
    return "unknown";
}

/* The geometry `cols` and `rows` show: the slot's text geometry, which for a
 * pseudo slot is the size its master set. Returns WASMOS_OK, or
 * WASMOS_ERR_VT_NO_TTY_FOR_SOURCE for the GUI slot, which has no text grid and
 * registers neither leaf; a token for one renders "node gone". */
static int slot_geometry(const vt_slot_t* slot, uint16_t* cols, uint16_t* rows) {
    if (slot->kind == VT_SLOT_GUI) {
        return WASMOS_ERR_VT_NO_TTY_FOR_SOURCE;
    }
    *cols = slot->tty.cols;
    *rows = slot->tty.rows;
    return WASMOS_OK;
}

static uint32_t pid_of(const vt_sysfs_view_t* view, int32_t endpoint) {
    return endpoint >= 0 && view->pid_of ? view->pid_of(view->user, endpoint) : 0u;
}

int32_t vt_sysfs_render(const vt_sysfs_view_t* view, uint64_t token, char* out, uint32_t cap) {
    int n;
    if (token == VT_SYSFS_TOKEN_VISIBLE || token == VT_SYSFS_TOKEN_SERIAL) {
        n = snprintf(out,
                     cap,
                     "%u\n",
                     (unsigned)(token == VT_SYSFS_TOKEN_VISIBLE ? view->visible : view->serial));
    } else {
        if ((uint32_t)(token >> 56) != VT_SYSFS_GROUP_SLOT) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        const vt_slot_t* slot = vt_slots_get(view->slots, (uint32_t)(token >> 8));
        if (!slot) {
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
        switch ((uint32_t)token & 0xFFu) {
        case VT_SYSFS_KIND:
            n = snprintf(out, cap, "%s\n", kind_name(slot->kind));
            break;
        case VT_SYSFS_COLS:
        case VT_SYSFS_ROWS: {
            uint16_t cols = 0;
            uint16_t rows = 0;
            if (slot_geometry(slot, &cols, &rows) != WASMOS_OK) {
                return WASMOS_ERR_SYSFS_NODE_GONE;
            }
            n = snprintf(out,
                         cap,
                         "%u\n",
                         (unsigned)(((uint32_t)token & 0xFFu) == VT_SYSFS_COLS ? cols : rows));
            break;
        }
        case VT_SYSFS_MODE:
            n = snprintf(out,
                         cap,
                         "%s, echo %s\n",
                         slot->tty.input_canonical ? "cooked" : "raw",
                         slot->tty.input_echo ? "on" : "off");
            break;
        case VT_SYSFS_SHELL:
            n = snprintf(out, cap, "%u\n", (unsigned)pid_of(view, slot->reader_ep));
            break;
        case VT_SYSFS_OWNER:
            if (slot->kind != VT_SLOT_PSEUDO) {
                return WASMOS_ERR_SYSFS_NODE_GONE;
            }
            n = snprintf(out, cap, "%u\n", (unsigned)slot->pty_owner_pid);
            break;
        default:
            return WASMOS_ERR_SYSFS_NODE_GONE;
        }
    }
    if (n < 0 || (uint32_t)n >= cap) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    return (int32_t)n;
}
