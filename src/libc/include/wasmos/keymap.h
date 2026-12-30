/* keymap.h - the vt's keyboard layouts as a client names and reads them.
 *
 * The vt is the system's only keyboard decoder; a layout is a file of
 * VT_KEYMAP_DIR, <name>.kmap, generated from XKB (scripts/gen_keymaps.py). The
 * design is docs/architecture/19-virtual-terminal.md, "Keyboard layouts"; the
 * opcode is VT_IPC_SET_KEYMAP_REQ (abi/opcodes.yaml) and the codes it fails
 * with are the vt domain's KEYMAP_* codes (abi/errors.yaml).
 *
 * A layout name is 1 to VT_KEYMAP_NAME_MAX characters of A-Z a-z 0-9 '_' '-',
 * the first a letter or a digit: "<layout>[-<variant>]", as "de-nodeadkeys".
 *
 * Request descriptor (VT_IPC_SET_KEYMAP_REQ): arg0=buffer_id, arg1=byte offset,
 * arg2=size, in a buffer the SENDER owns and lends the vt READ -- the sender is
 * the client of the exchange (docs/architecture/12-dma-transfers.md), so it
 * acquires the buffer and releases it once the answer has arrived:
 *
 *     vt_keymap_request_t                   at the request's offset
 *     char name[name_len]                   right after it, no NUL
 *
 * size is sizeof(vt_keymap_request_t) + name_len. The vt reads the descriptor
 * when the request arrives and answers once the layout file is read. All
 * fields are little-endian and naturally aligned. */
#ifndef WASMOS_LIBC_WASMOS_KEYMAP_H
#define WASMOS_LIBC_WASMOS_KEYMAP_H

#include <stdint.h>

/* Where the installed layouts are: one <name>.kmap per layout. */
#define VT_KEYMAP_DIR "/boot/system/keymaps"

/* The boot configuration: the layout the vt loads when the filesystem comes
 * up. Text; `#` begins a comment line, and the first other line is
 *
 *     layout <name>
 *
 * A file that is missing, names no layout, cannot be parsed or names one that
 * is not installed leaves the build's default layout (Kconfig "Default
 * keyboard layout").
 *
 * keymap.set gates only the live switch (VT_IPC_SET_KEYMAP_REQ); this file is
 * protected by nothing but the write permissions of the volume it is on.
 *
 * TODO(#1239): the file is on /boot, which
 * docs/architecture/42-system-volumes-and-search-paths.md step 8 makes
 * read-only; until it moves to /wasmos/etc/keyboard (step 7) a read-only
 * /boot would make `keymap set --save` fail. */
#define VT_KEYMAP_CONFIG_PATH "/boot/system/keyboard"

/* The active layout's name, one line, rendered by the vt
 * (docs/architecture/40-sysfs.md, "`tty/`"); "builtin" while the vt's
 * built-in US layout decodes. */
#define VT_KEYMAP_SYSFS_PATH "/sys/tty/keymap"

/* The longest layout name. */
#define VT_KEYMAP_NAME_MAX 63u

#define VT_KEYMAP_REQUEST_VERSION 1u

typedef struct {
    uint32_t version;  /* VT_KEYMAP_REQUEST_VERSION */
    uint32_t name_len; /* bytes of the name that follow */
} vt_keymap_request_t;

#endif
