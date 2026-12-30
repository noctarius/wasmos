/* vt_sysfs.h - the vt's nodes in sysfs: the /dev/tty stream
 * (devices/char/tty) and the slot table under /sys/tty
 * (docs/architecture/40-sysfs.md, "`tty/`"; 19-virtual-terminal.md).
 *
 *   tty/
 *     visible      the visible slot's number
 *     serial       the serial-bound slot's number
 *     keymap       the active keyboard layout's name (vt_keymap_load.h),
 *                  "builtin" while the built-in US layout decodes
 *     <n>/         one directory per live slot, named by its number
 *       kind       gui | text | pseudo
 *       cols rows  the slot's text geometry; not on the GUI slot, which has none
 *       mode       "cooked" or "raw", then ", echo on" or ", echo off"
 *       shell      pid of the process owning the slot's reader endpoint, 0 for none
 *       owner      pseudo slots only: pid of the master that opened it
 *
 * Every leaf is one line ending in '\n', rendered from the slot table when it
 * is read; nothing is cached here. This module holds no IPC: what it registers
 * goes through an add callback, and endpoints become pids through a callback,
 * so vt_main.c binds both to libsys and the kernel and a host test binds them
 * to fakes.
 *
 * A token names a node by what it shows:
 *
 *   bits 56..63  group: 0 for the vt's fixed nodes, VT_SYSFS_GROUP_SLOT for a
 *                slot's directory and attributes
 *   bits  8..39  the slot's number, never given to another slot
 *                (vt_slots.h), so a token of a closed slot matches no later one
 *   bits  0..7   the attribute (vt_sysfs_attr_t); 0 is the slot's directory
 *
 * The fixed nodes' tokens are small constants in group 0. */
#ifndef WASMOS_VT_SYSFS_H
#define WASMOS_VT_SYSFS_H

#include <stdint.h>

#include "vt_slots.h"

/* devices/char/tty, the /dev/tty stream (vt_ttydev.h). */
#define VT_SYSFS_TOKEN_DEV_TTY 1u
/* tty/, tty/visible, tty/serial, tty/keymap. */
#define VT_SYSFS_TOKEN_ROOT 2u
#define VT_SYSFS_TOKEN_VISIBLE 3u
#define VT_SYSFS_TOKEN_SERIAL 4u
#define VT_SYSFS_TOKEN_KEYMAP 5u

#define VT_SYSFS_GROUP_SLOT 1u

typedef enum {
    VT_SYSFS_SLOT_DIR = 0,
    VT_SYSFS_KIND = 1,
    VT_SYSFS_COLS = 2,
    VT_SYSFS_ROWS = 3,
    VT_SYSFS_MODE = 4,
    VT_SYSFS_SHELL = 5,
    VT_SYSFS_OWNER = 6,
} vt_sysfs_attr_t;

/* The token of slot `number`'s directory (VT_SYSFS_SLOT_DIR) or attribute. */
uint64_t vt_sysfs_slot_token(uint32_t number, vt_sysfs_attr_t attr);

/* Queue one node for registration: the wasmos_sys_sysfs_owner_add fields
 * without a LINK target. Returns 0 or a negative code. */
typedef int32_t (*vt_sysfs_add_fn)(void* user, uint64_t parent_token, uint64_t token, uint8_t kind,
                                   const char* name);

/* Queue `slot`'s directory and its attributes, `owner` for a pseudo slot only.
 * The directory attaches by its path, tty/<n>, so the owner helper sends it as
 * a REGISTER of its own and a refusal costs this slot alone. Returns 0, or the
 * add's code for the directory, in which case nothing below it is queued. */
int32_t vt_sysfs_add_slot(const vt_slot_t* slot, vt_sysfs_add_fn add, void* user);

/* Queue the whole subtree: tty/ with visible, serial and keymap, then every live slot
 * (vt_sysfs_add_slot). Run for every sysfs that appears. */
void vt_sysfs_add_tree(vt_slots_t* slots, vt_sysfs_add_fn add, void* user);

/* What a render reads beside the slot table. `keymap` is the active layout's
 * name. `pid_of` names the process that owns an endpoint: its pid, or 0 when
 * the endpoint is not live. */
typedef struct {
    vt_slots_t* slots;
    uint32_t visible;
    uint32_t serial;
    const char* keymap;
    uint32_t (*pid_of)(void* user, int32_t endpoint);
    void* user;
} vt_sysfs_view_t;

/* Render the leaf `token` names into `out` (`cap` bytes), newline-terminated.
 * Returns its length; WASMOS_ERR_SYSFS_NODE_GONE for a token that names no
 * leaf of a live slot (a closed slot, a directory, the stream, `owner` of a
 * slot that is not pseudo); WASMOS_ERR_SYSFS_BAD_REQUEST when `cap` cannot
 * hold the line. */
int32_t vt_sysfs_render(const vt_sysfs_view_t* view, uint64_t token, char* out, uint32_t cap);

#endif
