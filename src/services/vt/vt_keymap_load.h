/* vt_keymap_load.h - the vt's read of its keyboard layout file.
 *
 * The layout file is read through the filesystem once fs.vfs is reported: a
 * FS_IPC_READ_PATH_REQ of the libsys fs layer's callback form on the vt's loop
 * (wasmos/libsys.h, "The libsys fs layer"), the file's bytes landing in the
 * record's own buffer and handed to `apply`. Until a read ends, and for good
 * when one fails, the built-in US layout decodes, so keyboard input always
 * works (vt_main.c). A read that fs-manager's end stops -- its send refused
 * WASMOS_PEER_GONE or WASMOS_NOMEM, the read ended WASMOS_PEER_GONE, or the
 * read dropped because fs-manager ended (vt_keymap_load_abandon) -- leaves the
 * layout unread, and the next filesystem the vt's watch reports reads it. A
 * layout read once is not read again when fs-manager restarts. The vt is
 * single-threaded; nothing locks. */
#ifndef WASMOS_VT_KEYMAP_LOAD_H
#define WASMOS_VT_KEYMAP_LOAD_H

#include <stdint.h>

#include "wasmos/libsys.h"

/* The most of the layout file read; a longer file is cut there (READ_PATH
 * returns at most result_max bytes) and its rows up to the cut apply. */
#define VT_KEYMAP_MAX 4096u

typedef enum {
    VT_KEYMAP_UNREAD,  /* no read has ended: the next start reads */
    VT_KEYMAP_READING, /* the read is in flight */
    VT_KEYMAP_DONE,    /* a read ended, loaded or failed: nothing reads again */
} vt_keymap_state_t;

/* Apply `len` bytes of a layout file; returns the rows applied. */
typedef int (*vt_keymap_apply_fn)(const char* data, uint32_t len);

typedef struct {
    wasmos_sys_event_loop_t* loop;
    const char* path;
    vt_keymap_apply_fn apply;
    vt_keymap_state_t state;
    wasmos_sys_wasm_fs_request_t req;
    char buf[VT_KEYMAP_MAX];
} vt_keymap_load_t;

/* An unread layout at `path`, read on `loop` and applied with `apply`. */
void vt_keymap_load_init(vt_keymap_load_t* k, wasmos_sys_event_loop_t* loop, const char* path,
                         vt_keymap_apply_fn apply);

/* fs-manager is reported at `fs_endpoint`: read the layout unless it is read
 * or being read. */
void vt_keymap_load_start(vt_keymap_load_t* k, int32_t fs_endpoint);

/* fs-manager ended: a read in flight is cancelled and the layout is unread
 * again; a layout read stays read. */
void vt_keymap_load_abandon(vt_keymap_load_t* k);

#endif /* WASMOS_VT_KEYMAP_LOAD_H */
