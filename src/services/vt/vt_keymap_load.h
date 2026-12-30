/* vt_keymap_load.h - the vt's reads of its keyboard layout: the boot
 * selection and a switch while the system runs.
 *
 * Every read is a FS_IPC_READ_PATH_REQ of the libsys fs layer's callback form
 * on the vt's loop (wasmos/libsys.h, "The libsys fs layer"), the file's bytes
 * landing in the record's own buffer. One read is in flight at a time.
 *
 * Boot selection, once fs.vfs is reported (vt_keymap_load_start): the
 * configuration file (VT_KEYMAP_CONFIG_PATH, vt_keymap_config_parse) names
 * the layout. A configuration that is missing, cannot be read, is empty,
 * names no layout, cannot be parsed or names an invalid one selects the build's
 * default layout (`fallback`), and so does a named layout whose file cannot be
 * read (not installed). The layout file read is handed to `apply`; one that
 * applies no row, or is longer than VT_KEYMAP_MAX, is malformed, and the
 * built-in US layout stays, as it does when the default layout's own file
 * cannot be read. Each outcome is logged. Until a layout applies, and for good
 * when none does, the built-in US layout decodes, so keyboard input always
 * works (vt_main.c).
 *
 * A boot selection that fs-manager's end stops -- a send refused
 * WASMOS_PEER_GONE or WASMOS_NOMEM, a read ended WASMOS_PEER_GONE, or a read
 * dropped because fs-manager ended (vt_keymap_load_abandon) -- is made again,
 * from the configuration, from the next filesystem the vt's watch reports. A
 * selection made once is not made again when fs-manager restarts.
 *
 * Switch (vt_keymap_load_switch), once the boot selection is made: the named
 * layout's file is read and applied as at boot, and `switched` runs with the
 * outcome: 0 and the rows applied, or WASMOS_ERR_VT_KEYMAP_NOT_INSTALLED for a
 * file fs-manager does not find, WASMOS_ERR_VT_KEYMAP_MALFORMED, another code
 * the read ended with, or WASMOS_PEER_GONE when fs-manager ended first; on any
 * failure the layout in use stays.
 *
 * The active layout's name (vt_keymap_load_active) is spelled as the file
 * spells itself (vt_keymap_file_name) when that matches the name read
 * ignoring case -- a FAT lookup is case-insensitive -- else as it was asked
 * for. The vt is single-threaded; nothing locks. */
#ifndef WASMOS_VT_KEYMAP_LOAD_H
#define WASMOS_VT_KEYMAP_LOAD_H

#include <stdint.h>

#include "wasmos/keymap.h"
#include "wasmos/libsys.h"

/* The most of a layout or configuration file the vt reads; a layout file
 * longer than this is malformed. scripts/gen_keymaps.py refuses to write one
 * (KMAP_MAX). */
#define VT_KEYMAP_MAX 8192u

/* The name the active layout has while the built-in US layout decodes. */
#define VT_KEYMAP_BUILTIN "builtin"

/* The longest layout path: VT_KEYMAP_DIR "/<name>.kmap" and its NUL. */
#define VT_KEYMAP_PATH_MAX (sizeof(VT_KEYMAP_DIR) + VT_KEYMAP_NAME_MAX + 6u)

typedef enum {
    VT_KEYMAP_UNREAD,         /* no boot selection made: the next start makes it */
    VT_KEYMAP_READING_CONFIG, /* the configuration read is in flight */
    VT_KEYMAP_READING,        /* a layout file read is in flight */
    VT_KEYMAP_DONE,           /* idle: the boot selection is made */
} vt_keymap_state_t;

/* Replace the active layout with `len` bytes of a layout file; returns the
 * rows applied, 0 leaving the active layout as it was. */
typedef int (*vt_keymap_apply_fn)(const char* data, uint32_t len);

/* A switch ended: `status` 0 and `rows` applied, or the code it failed with. */
typedef void (*vt_keymap_switched_fn)(void* user, int32_t status, int rows);

typedef struct {
    wasmos_sys_event_loop_t* loop;
    const char* fallback; /* the build's default layout */
    vt_keymap_apply_fn apply;
    vt_keymap_switched_fn switched;
    void* user;
    vt_keymap_state_t state;
    uint8_t switching;   /* the read in flight is a switch's */
    int32_t fs_endpoint; /* where the read in flight went */
    char reading[VT_KEYMAP_NAME_MAX + 1u];
    char active[VT_KEYMAP_NAME_MAX + 1u];
    char path[VT_KEYMAP_PATH_MAX];
    wasmos_sys_wasm_fs_request_t req;
    /* One byte more than VT_KEYMAP_MAX, so a longer file reads as longer. */
    char buf[VT_KEYMAP_MAX + 1u];
} vt_keymap_load_t;

/* No boot selection yet, on `loop`; `fallback` is the build's default layout,
 * `apply` makes a file the active layout, `switched` reports a switch. */
void vt_keymap_load_init(vt_keymap_load_t* k, wasmos_sys_event_loop_t* loop, const char* fallback,
                         vt_keymap_apply_fn apply, vt_keymap_switched_fn switched, void* user);

/* fs-manager is reported at `fs_endpoint`: make the boot selection unless it
 * is made or being made. */
void vt_keymap_load_start(vt_keymap_load_t* k, int32_t fs_endpoint);

/* fs-manager ended: a read in flight is cancelled. A boot selection is made
 * again from the next filesystem; a switch ends WASMOS_PEER_GONE. */
void vt_keymap_load_abandon(vt_keymap_load_t* k);

/* Switch to the layout `len` bytes at `name` name, from fs-manager at
 * `fs_endpoint`. Returns 0 when the read is under way (`switched` runs once
 * it ends, never inside this call), else the refusal:
 * WASMOS_ERR_VT_KEYMAP_BAD_NAME, WASMOS_ERR_FS_NOT_READY before the boot
 * selection could start, WASMOS_ERR_VT_KEYMAP_BUSY while a read is in flight,
 * or the send's code. */
int32_t vt_keymap_load_switch(vt_keymap_load_t* k, int32_t fs_endpoint, const char* name,
                              uint32_t len);

/* The active layout's name; VT_KEYMAP_BUILTIN while the built-in decodes. */
const char* vt_keymap_load_active(const vt_keymap_load_t* k);

#endif /* WASMOS_VT_KEYMAP_LOAD_H */
