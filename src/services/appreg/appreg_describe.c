/* appreg_describe.c - one package file described (appreg_describe.h). */
#include "appreg_describe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pkg_probe.h"
#include "wasmos/app_verify.h"
#include "wasmos/wap_meta.h"
#include "wasmos_driver_abi.h"

struct appreg_describe {
    int busy;
    wasmos_sys_event_loop_t* loop;
    int32_t endpoint;
    int32_t proc_endpoint;
    appreg_describe_fn done;
    void* user;
    app_entry_t entry; /* what was read, then verified */
    wasmos_app_verify_t verify;
    int32_t verify_request; /* the verify in flight, 0 for none */
    int32_t verify_sent_at;
};

appreg_describe_t* appreg_describe_create(void) {
    return (appreg_describe_t*)calloc(1, sizeof(appreg_describe_t));
}

int appreg_describe_busy(const appreg_describe_t* job) {
    return job->busy;
}

static char* copy_n(const char* s, size_t len) {
    char* out = (char*)malloc(len + 1);
    if (out) {
        memcpy(out, s, len);
        out[len] = '\0';
    }
    return out;
}

static void entry_clear(app_entry_t* e) {
    free(e->name);
    free(e->category);
    free(e->path);
    free(e->args);
    free(e->icon);
    memset(e, 0, sizeof(*e));
}

/* End the job. The entry is taken out of the job first: `done` may start the
 * next job on it, which fills the job's entry anew. */
static void finish(appreg_describe_t* job, int32_t status) {
    const appreg_describe_fn done = job->done;
    void* user = job->user;
    app_entry_t entry = job->entry;
    memset(&job->entry, 0, sizeof(job->entry));
    job->busy = 0;
    done(user, status, status == WASMOS_ERR_NONE ? &entry : NULL);
    entry_clear(&entry);
}

/* The verify's answer, or its absence (`status` not WASMOS_ERR_NONE). */
static void verified(appreg_describe_t* job, int32_t status, const wasmos_app_verify_desc_t* d) {
    app_entry_t* e = &job->entry;
    e->trust_known = 1;
    if (status == WASMOS_ERR_NONE) {
        e->trust = (uint8_t)d->trust;
        if (d->trust != APP_TRUST_UNSIGNED)
            memcpy(e->key_id, d->key_id, sizeof(e->key_id));
    } else {
        e->trust = APP_TRUST_INVALID;
        e->trust_flags |= WASMOS_APPREG_ENTRY_UNCHECKED;
        printf("[appreg] %s not verified: %d\n", e->path, (int)status);
    }
    finish(job, WASMOS_ERR_NONE);
}

static void on_verified(void* user, const wasmos_ipc_message_t* msg) {
    appreg_describe_t* job = (appreg_describe_t*)user;
    job->verify_request = 0;
    wasmos_app_verify_desc_t d;
    const int32_t status = wasmos_app_verify_result(&job->verify, msg, &d);
    wasmos_app_verify_release(&job->verify);
    verified(job, status, &d);
}

static void verify_start(appreg_describe_t* job) {
    int32_t a0, a1, a2, request = 0;
    int32_t rc = wasmos_app_verify_prepare(&job->verify, job->proc_endpoint, job->entry.path);
    if (rc == WASMOS_ERR_NONE) {
        wasmos_app_verify_args(&job->verify, &a0, &a1, &a2);
        if (wasmos_sys_intent_send(job->loop,
                                   job->proc_endpoint,
                                   job->endpoint,
                                   PROC_IPC_APP_VERIFY,
                                   a0,
                                   a1,
                                   a2,
                                   0,
                                   on_verified,
                                   job,
                                   &request) != 0) {
            wasmos_app_verify_release(&job->verify);
            rc = WASMOS_PEER_GONE;
        }
    }
    if (rc != WASMOS_ERR_NONE) {
        verified(job, rc, NULL);
        return;
    }
    job->verify_request = request;
    job->verify_sent_at = wasmos_sched_ticks();
}

/* The text at `key` of manifest `root` as a new string, NULL when it is not
 * there, empty, or memory is short. */
static char* manifest_text(const wasmos_cbor_item_t* root, const char* key) {
    wasmos_cbor_item_t item;
    const char* text;
    uint32_t len;
    if (wasmos_cbor_map_get(root, key, &item) != WASMOS_ERR_NONE ||
        wasmos_cbor_text(&item, &text, &len) != WASMOS_ERR_NONE || len == 0)
        return NULL;
    return copy_n(text, len);
}

/* Fill the entry's name and icon from the package's first `len` bytes, which
 * reach the end of its asset table. A package without an app manifest keeps
 * its file name and has no icon. */
static int32_t read_manifest(app_entry_t* e, const uint8_t* bytes, uint32_t len) {
    wasmos_wap_info_t info;
    wasmos_cbor_item_t root;
    if (wasmos_wap_read_header(bytes, len, &info) != WASMOS_ERR_NONE)
        return WASMOS_ERR_APPREG_NOT_A_PACKAGE;
    if (info.asset_count == 0 || len < info.asset_offset + info.asset_size)
        return WASMOS_ERR_NONE;
    const uint8_t* table = bytes + info.asset_offset;
    if (wasmos_wap_manifest(table, info.asset_size, info.asset_count, &root) != WASMOS_ERR_NONE)
        return WASMOS_ERR_NONE;
    char* title = manifest_text(&root, "display_name");
    if (title) {
        /* A tab or a line break would split a client's columns or lines. */
        for (char* c = title; *c; ++c)
            if (*c == '\t' || *c == '\n' || *c == '\r')
                *c = ' ';
        free(e->name);
        e->name = title;
    }
    char* icon = manifest_text(&root, "icon");
    wasmos_wap_asset_t asset;
    if (icon &&
        wasmos_wap_asset_find(table, info.asset_size, info.asset_count, icon, &asset) ==
            WASMOS_ERR_NONE &&
        asset.size > 0) {
        e->icon = (uint8_t*)malloc(asset.size);
        if (!e->icon) {
            free(icon);
            return WASMOS_NOMEM;
        }
        memcpy(e->icon, asset.data, asset.size);
        e->icon_size = asset.size;
        e->icon_format = asset.format;
    }
    free(icon);
    return WASMOS_ERR_NONE;
}

static void on_read(void* user, int32_t status, uint32_t cap_mask, const uint8_t* bytes,
                    uint32_t len) {
    appreg_describe_t* job = (appreg_describe_t*)user;
    if (status == WASMOS_ERR_NONE)
        status = read_manifest(&job->entry, bytes, len);
    else if (status != WASMOS_TIMEOUT && status != WASMOS_NOMEM)
        status = WASMOS_ERR_APPREG_NOT_A_PACKAGE;
    if (status != WASMOS_ERR_NONE) {
        finish(job, status);
        return;
    }
    job->entry.cap_mask = cap_mask;
    job->entry.caps_known = 1;
    verify_start(job);
}

int32_t appreg_describe_start(appreg_describe_t* job, wasmos_sys_event_loop_t* loop,
                              int32_t endpoint, int32_t fs_endpoint, int32_t proc_endpoint,
                              const char* path, appreg_describe_fn done, void* user) {
    if (job->busy)
        return WASMOS_AGAIN;
    if (!path || path[0] != '/' || !done)
        return WASMOS_INVAL;
    app_entry_t* e = &job->entry;
    memset(e, 0, sizeof(*e));
    const char* base = strrchr(path, '/') + 1;
    size_t base_len = strlen(base);
    if (base_len > 4 && strcmp(base + base_len - 4, ".wap") == 0)
        base_len -= 4;
    e->path = copy_n(path, strlen(path));
    e->name = copy_n(base, base_len);
    e->category = copy_n("", 0);
    e->args = copy_n("", 0);
    if (!e->path || !e->name || !e->category || !e->args) {
        entry_clear(e);
        return WASMOS_NOMEM;
    }
    job->loop = loop;
    job->endpoint = endpoint;
    job->proc_endpoint = proc_endpoint;
    job->done = done;
    job->user = user;
    job->verify_request = 0;
    /* Busy before the probe's send: a send made outside every callback may
     * run other requests' callbacks (wasmos/libsys.h, the callback form), and
     * one that reaches describe_next must find this describe taken. */
    job->busy = 1;
    const int32_t rc = pkg_probe_assets_start(loop, fs_endpoint, path, on_read, job);
    if (rc != WASMOS_ERR_NONE) {
        job->busy = 0;
        entry_clear(e);
        return rc;
    }
    return WASMOS_ERR_NONE;
}

void appreg_describe_tick(appreg_describe_t* job, int32_t now_ticks, int32_t stall_ticks) {
    if (!job->busy || job->verify_request <= 0 || now_ticks - job->verify_sent_at <= stall_ticks)
        return;
    /* The buffer is released with the intent, so an answer arriving later
     * matches nothing and writes nowhere. */
    wasmos_sys_intent_cancel(job->loop, job->verify_request);
    job->verify_request = 0;
    wasmos_app_verify_release(&job->verify);
    verified(job, WASMOS_TIMEOUT, NULL);
}
