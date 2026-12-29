/* vt_keymap_load.c - the vt's read of its keyboard layout file
 * (vt_keymap_load.h). */
#include "vt_keymap_load.h"

#include <stdio.h>

#include "wasmos_driver_abi.h"

void vt_keymap_load_init(vt_keymap_load_t* k, wasmos_sys_event_loop_t* loop, const char* path,
                         vt_keymap_apply_fn apply) {
    k->loop = loop;
    k->path = path;
    k->apply = apply;
    k->state = VT_KEYMAP_UNREAD;
    wasmos_sys_wasm_fs_request_init(&k->req);
}

static void vt_keymap_load_failed(const vt_keymap_load_t* k) {
    printf("[vt] keymap load failed (%s); using built-in US\n", k->path);
}

/* The read ended (wasmos_sys_wasm_fs_done_fn). A read the vt cancelled ends
 * nothing more (vt_keymap_load_abandon made the layout unread); one
 * fs-manager's end failed leaves it unread. */
static void vt_keymap_load_done(void* user, wasmos_sys_wasm_fs_request_t* request,
                                int32_t status) {
    vt_keymap_load_t* k = user;
    const int32_t total = status == 0 ? (int32_t)request->reply.arg0 : -1;
    if (status == WASMOS_ERR_CHAN_CANCELLED) {
        return;
    }
    if (status == WASMOS_PEER_GONE) {
        k->state = VT_KEYMAP_UNREAD;
        return;
    }
    k->state = VT_KEYMAP_DONE;
    if (total <= 0 || (uint32_t)total > sizeof(k->buf)) {
        vt_keymap_load_failed(k);
        return;
    }
    const int rows = k->apply(k->buf, (uint32_t)total);
    printf("[vt] keymap loaded: %s (%d rows)\n", k->path, rows);
}

void vt_keymap_load_start(vt_keymap_load_t* k, int32_t fs_endpoint) {
    if (k->state != VT_KEYMAP_UNREAD || fs_endpoint < 0) {
        return;
    }
    /* Reading before the send: the layer may run other requests' callbacks
     * inside it (wasmos/libsys.h, the callback form). */
    k->state = VT_KEYMAP_READING;
    const int32_t rc = wasmos_sys_wasm_fs_path_send_cb(k->loop,
                                                       &k->req,
                                                       fs_endpoint,
                                                       FS_IPC_READ_PATH_REQ,
                                                       k->path,
                                                       0,
                                                       k->buf,
                                                       (uint32_t)sizeof(k->buf),
                                                       vt_keymap_load_done,
                                                       k);
    if (rc == WASMOS_PEER_GONE || rc == WASMOS_NOMEM) {
        /* fs-manager ended before the send, or memory was short: the next
         * filesystem reported reads it. */
        k->state = VT_KEYMAP_UNREAD;
    } else if (rc != 0) {
        k->state = VT_KEYMAP_DONE;
        vt_keymap_load_failed(k);
    }
}

void vt_keymap_load_abandon(vt_keymap_load_t* k) {
    if (k->state != VT_KEYMAP_READING) {
        return;
    }
    wasmos_sys_wasm_fs_request_cancel(&k->req);
    k->state = VT_KEYMAP_UNREAD;
}
