/* vt_keymap_load.c - the vt's reads of its keyboard layout
 * (vt_keymap_load.h). */
#include "vt_keymap_load.h"

#include <stdio.h>

#include "vt_keymap.h"
#include "wasmos_driver_abi.h"

static void copy_name(char* dst, const char* src) {
    uint32_t i = 0;
    for (; src[i] != '\0' && i < VT_KEYMAP_NAME_MAX; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

static int same_name(const char* a, const char* b) {
    uint32_t i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        ++i;
    }
    return a[i] == b[i];
}

void vt_keymap_load_init(vt_keymap_load_t* k, wasmos_sys_event_loop_t* loop, const char* fallback,
                         vt_keymap_apply_fn apply, vt_keymap_switched_fn switched, void* user) {
    k->loop = loop;
    k->fallback = fallback;
    k->apply = apply;
    k->switched = switched;
    k->user = user;
    k->state = VT_KEYMAP_UNREAD;
    k->switching = 0;
    k->fs_endpoint = -1;
    k->reading[0] = '\0';
    copy_name(k->active, VT_KEYMAP_BUILTIN);
    k->path[0] = '\0';
    wasmos_sys_wasm_fs_request_init(&k->req);
}

const char* vt_keymap_load_active(const vt_keymap_load_t* k) {
    return k->active;
}

static void vt_keymap_load_config_done(void* user, wasmos_sys_wasm_fs_request_t* request,
                                       int32_t status);
static void vt_keymap_load_map_done(void* user, wasmos_sys_wasm_fs_request_t* request,
                                    int32_t status);

/* A switch ended: idle again, and its requester told. */
static void vt_keymap_load_switch_end(vt_keymap_load_t* k, int32_t status, int rows) {
    k->state = VT_KEYMAP_DONE;
    k->switching = 0;
    if (k->switched) {
        k->switched(k->user, status, rows);
    }
}

/* Send the read of layout `name`. Returns the send's code; on a refusal the
 * caller decides what follows. */
static int32_t vt_keymap_load_send_map(vt_keymap_load_t* k, const char* name) {
    if (vt_keymap_path(name, k->path, (uint32_t)sizeof(k->path)) < 0) {
        return WASMOS_ERR_VT_KEYMAP_BAD_NAME;
    }
    copy_name(k->reading, name);
    /* Reading before the send: the layer may run other requests' callbacks
     * inside it (wasmos/libsys.h, the callback form). */
    k->state = VT_KEYMAP_READING;
    return wasmos_sys_wasm_fs_path_send_cb(k->loop,
                                           &k->req,
                                           k->fs_endpoint,
                                           FS_IPC_READ_PATH_REQ,
                                           k->path,
                                           0,
                                           k->buf,
                                           (uint32_t)sizeof(k->buf),
                                           vt_keymap_load_map_done,
                                           k);
}

/* The boot selection reads layout `name`. A send that fs-manager's end or
 * short memory refuses leaves the selection unmade; any other refusal keeps
 * the built-in. */
static void vt_keymap_load_boot_map(vt_keymap_load_t* k, const char* name) {
    const int32_t rc = vt_keymap_load_send_map(k, name);
    if (rc == WASMOS_PEER_GONE || rc == WASMOS_NOMEM) {
        k->state = VT_KEYMAP_UNREAD;
    } else if (rc != 0) {
        k->state = VT_KEYMAP_DONE;
        printf("[vt] keymap load failed (%s, %s); using built-in US\n",
               name,
               wasmos_error_code_name((wasmos_error_code_t)rc));
    }
}

void vt_keymap_load_start(vt_keymap_load_t* k, int32_t fs_endpoint) {
    if (k->state != VT_KEYMAP_UNREAD || fs_endpoint < 0) {
        return;
    }
    k->fs_endpoint = fs_endpoint;
    k->switching = 0;
    k->state = VT_KEYMAP_READING_CONFIG;
    const int32_t rc = wasmos_sys_wasm_fs_path_send_cb(k->loop,
                                                       &k->req,
                                                       fs_endpoint,
                                                       FS_IPC_READ_PATH_REQ,
                                                       VT_KEYMAP_CONFIG_PATH,
                                                       0,
                                                       k->buf,
                                                       (uint32_t)sizeof(k->buf),
                                                       vt_keymap_load_config_done,
                                                       k);
    if (rc == WASMOS_PEER_GONE || rc == WASMOS_NOMEM) {
        k->state = VT_KEYMAP_UNREAD;
    } else if (rc != 0) {
        printf("[vt] keymap config %s unreadable (%s); default %s\n",
               VT_KEYMAP_CONFIG_PATH,
               wasmos_error_code_name((wasmos_error_code_t)rc),
               k->fallback);
        vt_keymap_load_boot_map(k, k->fallback);
    }
}

/* The configuration read ended (wasmos_sys_wasm_fs_done_fn). */
static void vt_keymap_load_config_done(void* user, wasmos_sys_wasm_fs_request_t* request,
                                       int32_t status) {
    vt_keymap_load_t* k = user;
    if (status == WASMOS_ERR_CHAN_CANCELLED) {
        return; /* vt_keymap_load_abandon decides what follows */
    }
    if (status == WASMOS_PEER_GONE) {
        k->state = VT_KEYMAP_UNREAD;
        return;
    }
    char name[VT_KEYMAP_NAME_MAX + 1u];
    int32_t parsed = status;
    if (status == WASMOS_ERR_FS_RANGE) {
        /* TODO(#1241): fs-manager answers READ_PATH of an empty file
         * fs.RANGE rather than 0 bytes; an emptied configuration names no
         * layout, so the code is read as that. */
        parsed = 0;
    } else if (status == 0) {
        uint32_t total = (uint32_t)request->reply.arg0;
        if (total > VT_KEYMAP_MAX) {
            total = VT_KEYMAP_MAX;
        }
        parsed = vt_keymap_config_parse(k->buf, total, name, (uint32_t)sizeof(name));
    }
    if (parsed > 0) {
        vt_keymap_load_boot_map(k, name);
        return;
    }
    if (parsed == 0) {
        printf("[vt] keymap config %s names no layout; default %s\n",
               VT_KEYMAP_CONFIG_PATH,
               k->fallback);
    } else {
        printf("[vt] keymap config %s: %s; default %s\n",
               VT_KEYMAP_CONFIG_PATH,
               wasmos_error_code_name((wasmos_error_code_t)parsed),
               k->fallback);
    }
    vt_keymap_load_boot_map(k, k->fallback);
}

/* A layout file read ended (wasmos_sys_wasm_fs_done_fn). */
static void vt_keymap_load_map_done(void* user, wasmos_sys_wasm_fs_request_t* request,
                                    int32_t status) {
    vt_keymap_load_t* k = user;
    if (status == WASMOS_ERR_CHAN_CANCELLED) {
        return; /* vt_keymap_load_abandon decides what follows */
    }
    if (status == WASMOS_PEER_GONE) {
        if (k->switching) {
            vt_keymap_load_switch_end(k, WASMOS_PEER_GONE, 0);
        } else {
            k->state = VT_KEYMAP_UNREAD;
        }
        return;
    }
    if (status != 0) {
        const int32_t code =
            status == WASMOS_ERR_FS_NOT_FOUND ? WASMOS_ERR_VT_KEYMAP_NOT_INSTALLED : status;
        if (k->switching) {
            vt_keymap_load_switch_end(k, code, 0);
            return;
        }
        if (!same_name(k->reading, k->fallback)) {
            printf("[vt] keymap %s: %s; default %s\n",
                   k->path,
                   wasmos_error_code_name((wasmos_error_code_t)code),
                   k->fallback);
            vt_keymap_load_boot_map(k, k->fallback);
            return;
        }
        k->state = VT_KEYMAP_DONE;
        printf("[vt] keymap load failed (%s, %s); using built-in US\n",
               k->path,
               wasmos_error_code_name((wasmos_error_code_t)code));
        return;
    }
    const uint32_t total = (uint32_t)request->reply.arg0;
    const int rows = total > 0u && total <= VT_KEYMAP_MAX ? k->apply(k->buf, total) : 0;
    if (rows <= 0) {
        if (k->switching) {
            vt_keymap_load_switch_end(k, WASMOS_ERR_VT_KEYMAP_MALFORMED, 0);
            return;
        }
        k->state = VT_KEYMAP_DONE;
        printf("[vt] keymap %s malformed (%s); using built-in US\n",
               k->path,
               total > VT_KEYMAP_MAX ? "longer than the vt reads" : "no row applies");
        return;
    }
    /* The active name is the installed file's own spelling: FAT finds
     * "de-T3.kmap" for "de-t3", and a case-sensitive volume would not, so
     * /sys/tty/keymap and a saved configuration name it as the file does. */
    char spelled[VT_KEYMAP_NAME_MAX + 1u];
    if (vt_keymap_file_name(k->buf, total, spelled, (uint32_t)sizeof(spelled)) > 0 &&
        vt_keymap_name_equal_nocase(spelled, k->reading)) {
        copy_name(k->active, spelled);
    } else {
        copy_name(k->active, k->reading);
    }
    printf("[vt] keymap loaded: %s (%d rows)\n", k->path, rows);
    if (k->switching) {
        vt_keymap_load_switch_end(k, 0, rows);
    } else {
        k->state = VT_KEYMAP_DONE;
    }
}

void vt_keymap_load_abandon(vt_keymap_load_t* k) {
    if (k->state != VT_KEYMAP_READING_CONFIG && k->state != VT_KEYMAP_READING) {
        return;
    }
    wasmos_sys_wasm_fs_request_cancel(&k->req);
    if (k->switching) {
        vt_keymap_load_switch_end(k, WASMOS_PEER_GONE, 0);
    } else {
        k->state = VT_KEYMAP_UNREAD;
    }
}

int32_t vt_keymap_load_switch(vt_keymap_load_t* k, int32_t fs_endpoint, const char* name,
                              uint32_t len) {
    char wanted[VT_KEYMAP_NAME_MAX + 1u];
    if (!vt_keymap_name_valid(name, len)) {
        return WASMOS_ERR_VT_KEYMAP_BAD_NAME;
    }
    if (k->state == VT_KEYMAP_UNREAD || fs_endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    if (k->state != VT_KEYMAP_DONE) {
        return WASMOS_ERR_VT_KEYMAP_BUSY;
    }
    for (uint32_t i = 0; i < len; ++i) {
        wanted[i] = name[i];
    }
    wanted[len] = '\0';
    k->fs_endpoint = fs_endpoint;
    k->switching = 1;
    const int32_t rc = vt_keymap_load_send_map(k, wanted);
    if (rc != 0) {
        k->state = VT_KEYMAP_DONE;
        k->switching = 0;
    }
    return rc;
}
