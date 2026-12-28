/* stubs_fs_backend_trust_zig.c - the C side of
 * tests/unit/test_fs_backend_trust.zig: the kernel and process-manager calls
 * the trust unit (src/drivers/fs/common/fs_backend_trust.c) makes, answered
 * from a fixed table, and the C layout of fsbt_info_t the binding's Info must
 * match. Endpoint 10 belongs to context 5 (fs-manager), 11 to context 6; any
 * other endpoint is dead. */

#include <stddef.h>
#include <string.h>

#include "fs_backend_trust.h"
#include "wasmos_status.h"

static int g_resumes;

int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    if (endpoint == 10) {
        return 5;
    }
    if (endpoint == 11) {
        return 6;
    }
    return WASMOS_NOENT;
}

void wasmos_sys_chan_service_resume(wasmos_sys_chan_service_t* svc) {
    (void)svc;
    g_resumes++;
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    (void)dest, (void)src, (void)type, (void)request_id;
    (void)arg0, (void)arg1, (void)arg2, (void)arg3;
    return 0;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return 1;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id, (void)src, (void)len, (void)offset;
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

int32_t wasmos_sched_ticks(void) {
    return 0;
}

int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    set->loop = loop;
    set->proc_endpoint = proc_endpoint;
    return 0;
}

int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)name, (void)timeout_ms;
    watch->set = set;
    watch->on_bind = on_bind;
    watch->on_fail = on_fail;
    watch->user = user;
    watch->active = 1;
    return 0;
}

void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    watch->active = 0;
}

int fsbt_zig_resumes(void) {
    return g_resumes;
}

/* The packed code a request from a context other than the holder's completes
 * with. */
int32_t fsbt_zig_not_authorized(void) {
    return WASMOS_ERR_FS_NOT_AUTHORIZED;
}

/* sizeof(fsbt_info_t), then the offsets of kind, context, msg and ref. */
void fsbt_zig_layout(uint32_t out[5]) {
    out[0] = (uint32_t)sizeof(fsbt_info_t);
    out[1] = (uint32_t)offsetof(fsbt_info_t, kind);
    out[2] = (uint32_t)offsetof(fsbt_info_t, context);
    out[3] = (uint32_t)offsetof(fsbt_info_t, msg);
    out[4] = (uint32_t)offsetof(fsbt_info_t, ref);
}

/* The loop a watch is started on: storage only, nothing polls it here. */
static wasmos_sys_event_loop_t g_loop;

void* fsbt_zig_loop(void) {
    return &g_loop;
}
