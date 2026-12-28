#include "pm_fs_orphans.h"

#include "wasmos_opcodes.h"

static pm_fs_orphan_t* pm_fs_orphan_new(list_t* orphans) {
    list_iter_t it;
    pm_fs_orphan_t* o = (pm_fs_orphan_t*)list_first(orphans, &it);
    while (o && o->in_use) {
        o = (pm_fs_orphan_t*)list_next(&it);
    }
    if (!o) {
        o = (pm_fs_orphan_t*)list_alloc(orphans);
        if (!o) {
            return 0;
        }
    }
    o->in_use = 1;
    o->state = 0;
    o->fs_endpoint = 0;
    o->request_id = 0;
    o->fd = -1;
    return o;
}

int pm_fs_orphan_open_abandoned(list_t* orphans, uint32_t fs_endpoint, uint32_t request_id) {
    pm_fs_orphan_t* o = pm_fs_orphan_new(orphans);
    if (!o) {
        return -1;
    }
    o->state = PM_FS_ORPHAN_OPEN_PENDING;
    o->fs_endpoint = fs_endpoint;
    o->request_id = request_id;
    return 0;
}

int pm_fs_orphan_close(list_t* orphans, uint32_t fs_endpoint, int32_t fd) {
    if (fd < 0) {
        return -1;
    }
    pm_fs_orphan_t* o = pm_fs_orphan_new(orphans);
    if (!o) {
        return -1;
    }
    o->state = PM_FS_ORPHAN_CLOSE_UNSENT;
    o->fs_endpoint = fs_endpoint;
    o->fd = fd;
    return 0;
}

pm_fs_orphan_t* pm_fs_orphan_next_unsent(list_t* orphans, uint32_t fs_endpoint) {
    list_iter_t it;
    pm_fs_orphan_t* found = 0;
    for (pm_fs_orphan_t* o = (pm_fs_orphan_t*)list_first(orphans, &it); o;
         o = (pm_fs_orphan_t*)list_next(&it)) {
        if (!o->in_use) {
            continue;
        }
        if (o->fs_endpoint != fs_endpoint) {
            o->in_use = 0;
            continue;
        }
        if (!found && o->state == PM_FS_ORPHAN_CLOSE_UNSENT) {
            found = o;
        }
    }
    return found;
}

void pm_fs_orphan_sent(pm_fs_orphan_t* orphan, uint32_t request_id) {
    orphan->state = PM_FS_ORPHAN_CLOSE_PENDING;
    orphan->request_id = request_id;
}

void pm_fs_orphan_send_refused(pm_fs_orphan_t* orphan) {
    orphan->in_use = 0;
}

int pm_fs_orphan_reply(list_t* orphans, uint32_t request_id, uint32_t type, int32_t arg0) {
    list_iter_t it;
    for (pm_fs_orphan_t* o = (pm_fs_orphan_t*)list_first(orphans, &it); o;
         o = (pm_fs_orphan_t*)list_next(&it)) {
        if (!o->in_use || o->state == PM_FS_ORPHAN_CLOSE_UNSENT || o->request_id != request_id) {
            continue;
        }
        if (o->state == PM_FS_ORPHAN_OPEN_PENDING) {
            if (type == FS_IPC_RESP && arg0 >= 0) {
                o->state = PM_FS_ORPHAN_CLOSE_UNSENT;
                o->fd = arg0;
            } else {
                o->in_use = 0;
            }
            return 1;
        }
        /* Every answer to a CLOSE ends the orphan: fs-manager never paces the
         * process manager, so no answer to it is retryable
         * (docs/architecture/33-completion-ports.md, "Plain IPC"), and
         * FS_BUSY is final. */
        o->in_use = 0;
        return 1;
    }
    return 0;
}

uint32_t pm_fs_orphans_live(list_t* orphans) {
    list_iter_t it;
    uint32_t live = 0;
    for (pm_fs_orphan_t* o = (pm_fs_orphan_t*)list_first(orphans, &it); o;
         o = (pm_fs_orphan_t*)list_next(&it)) {
        if (o->in_use) {
            live++;
        }
    }
    return live;
}
