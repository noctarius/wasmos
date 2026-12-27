#include "pm_fs_send_gate.h"

#include "wasmos_opcodes.h"
#include "wasmos_status.h"

/* One sender waiting for a place. list_t iterates in no defined order, so
 * `seq` orders the FIFO. */
typedef struct {
    void* waiter;
    uint64_t seq;
} pm_fs_send_gate_waiter_t;

int pm_fs_send_gate_init(pm_fs_send_gate_t* gate) {
    gate->outstanding_count = 0;
    gate->released_count = 0;
    gate->peer_endpoint = IPC_ENDPOINT_NONE;
    gate->peer_context = 0;
    gate->next_seq = 0;
    if (list_init(&gate->waiters, sizeof(pm_fs_send_gate_waiter_t), LIST_IMPL_LINKED, 0) != 0) {
        return WASMOS_NOMEM;
    }
    return 0;
}

void pm_fs_send_gate_destroy(pm_fs_send_gate_t* gate) {
    list_destroy(&gate->waiters);
    gate->outstanding_count = 0;
    gate->released_count = 0;
}

/* Every outstanding request is forgotten; places kept for released waiters
 * stay kept, since those waiters are about to send. */
static uint32_t pm_fs_send_gate_free_all(pm_fs_send_gate_t* gate) {
    uint32_t freed = gate->outstanding_count;
    gate->outstanding_count = 0;
    return freed;
}

static uint32_t pm_fs_send_gate_held_count(const pm_fs_send_gate_t* gate) {
    return gate->outstanding_count + gate->released_count;
}

static pm_fs_send_gate_waiter_t* pm_fs_send_gate_find(pm_fs_send_gate_t* gate, const void* waiter) {
    list_iter_t it;
    for (pm_fs_send_gate_waiter_t* w = (pm_fs_send_gate_waiter_t*)list_first(&gate->waiters, &it);
         w;
         w = (pm_fs_send_gate_waiter_t*)list_next(&it)) {
        if (w->waiter == waiter) {
            return w;
        }
    }
    return 0;
}

static pm_fs_send_gate_waiter_t* pm_fs_send_gate_oldest(pm_fs_send_gate_t* gate) {
    list_iter_t it;
    pm_fs_send_gate_waiter_t* oldest = 0;
    for (pm_fs_send_gate_waiter_t* w = (pm_fs_send_gate_waiter_t*)list_first(&gate->waiters, &it);
         w;
         w = (pm_fs_send_gate_waiter_t*)list_next(&it)) {
        if (!oldest || w->seq < oldest->seq) {
            oldest = w;
        }
    }
    return oldest;
}

/* Whether a sender that is not a released waiter may take a place now. */
static int pm_fs_send_gate_open(pm_fs_send_gate_t* gate) {
    return pm_fs_send_gate_held_count(gate) < PM_FS_SEND_GATE_PLACES &&
           pm_fs_send_gate_oldest(gate) == 0;
}

/* Records request_id as holding a place. The caller has checked one is free. */
static void pm_fs_send_gate_hold(pm_fs_send_gate_t* gate, uint32_t request_id) {
    gate->outstanding[gate->outstanding_count++] = request_id;
}

void pm_fs_send_gate_peer(pm_fs_send_gate_t* gate, uint32_t endpoint, uint32_t context) {
    if (gate->peer_endpoint == endpoint && gate->peer_context == context) {
        return;
    }
    (void)pm_fs_send_gate_free_all(gate);
    gate->peer_endpoint = endpoint;
    gate->peer_context = context;
}

int pm_fs_send_gate_from_peer(const pm_fs_send_gate_t* gate, const ipc_message_t* msg) {
    return msg->type == WASMOS_IPC_HANGUP ||
           (gate->peer_endpoint != IPC_ENDPOINT_NONE && msg->source == gate->peer_endpoint);
}

uint32_t pm_fs_send_gate_received(pm_fs_send_gate_t* gate, const ipc_message_t* msg) {
    if (!pm_fs_send_gate_from_peer(gate, msg)) {
        return 0;
    }
    if (msg->type == WASMOS_IPC_HANGUP) {
        /* arg1 is the context that ended (docs/architecture/09-process-and-ipc.md,
         * "Peer Hangup"). The recorded context is forgotten with its places, so
         * a second hangup of it frees nothing a later peer holds. */
        if (gate->peer_context == 0 || msg->arg1 != gate->peer_context) {
            return 0;
        }
        gate->peer_context = 0;
        return pm_fs_send_gate_free_all(gate);
    }
    for (uint32_t i = 0; i < gate->outstanding_count; ++i) {
        if (gate->outstanding[i] == msg->request_id) {
            gate->outstanding[i] = gate->outstanding[--gate->outstanding_count];
            return 1;
        }
    }
    return 0;
}

int pm_fs_send_gate_request(pm_fs_send_gate_t* gate, void* waiter, uint32_t destination,
                            const ipc_message_t* msg) {
    if (!pm_fs_send_gate_open(gate)) {
        if (pm_fs_send_gate_find(gate, waiter)) {
            return PM_FS_SEND_GATE_WAITING;
        }
        pm_fs_send_gate_waiter_t* w = (pm_fs_send_gate_waiter_t*)list_alloc(&gate->waiters);
        if (!w) {
            return WASMOS_NOMEM;
        }
        w->waiter = waiter;
        w->seq = gate->next_seq++;
        return PM_FS_SEND_GATE_WAITING;
    }
    int rc = ipc_kernel_send_owed(destination, msg);
    if (rc != IPC_OK) {
        return rc;
    }
    pm_fs_send_gate_hold(gate, msg->request_id);
    return 0;
}

void* pm_fs_send_gate_next(pm_fs_send_gate_t* gate) {
    if (pm_fs_send_gate_held_count(gate) >= PM_FS_SEND_GATE_PLACES) {
        return 0;
    }
    pm_fs_send_gate_waiter_t* w = pm_fs_send_gate_oldest(gate);
    if (!w) {
        return 0;
    }
    void* waiter = w->waiter;
    (void)list_remove(&gate->waiters, w);
    gate->released_count++;
    return waiter;
}

int pm_fs_send_gate_send_released(pm_fs_send_gate_t* gate, uint32_t destination,
                                  const ipc_message_t* msg) {
    if (gate->released_count == 0) {
        return WASMOS_FULL;
    }
    gate->released_count--;
    int rc = ipc_kernel_send_owed(destination, msg);
    if (rc != IPC_OK) {
        return rc;
    }
    pm_fs_send_gate_hold(gate, msg->request_id);
    return 0;
}

void pm_fs_send_gate_leave(pm_fs_send_gate_t* gate, void* waiter) {
    pm_fs_send_gate_waiter_t* w = pm_fs_send_gate_find(gate, waiter);
    if (w) {
        (void)list_remove(&gate->waiters, w);
    }
}

int pm_fs_send_gate_try_owed(pm_fs_send_gate_t* gate, uint32_t destination,
                             const ipc_message_t* msg) {
    if (!pm_fs_send_gate_open(gate)) {
        return WASMOS_FULL;
    }
    int rc = ipc_kernel_send_owed(destination, msg);
    if (rc != IPC_OK) {
        return rc;
    }
    pm_fs_send_gate_hold(gate, msg->request_id);
    return 0;
}

int pm_fs_send_gate_try_plain(pm_fs_send_gate_t* gate, uint32_t sender_context,
                              uint32_t destination, const ipc_message_t* msg) {
    if (!pm_fs_send_gate_open(gate)) {
        return WASMOS_FULL;
    }
    int rc = ipc_send_from(sender_context, destination, msg);
    if (rc != IPC_OK) {
        return rc;
    }
    pm_fs_send_gate_hold(gate, msg->request_id);
    return 0;
}

uint32_t pm_fs_send_gate_held(const pm_fs_send_gate_t* gate) {
    return pm_fs_send_gate_held_count(gate);
}

uint32_t pm_fs_send_gate_waiting(pm_fs_send_gate_t* gate) {
    list_iter_t it;
    uint32_t n = 0;
    for (void* w = list_first(&gate->waiters, &it); w; w = list_next(&it)) {
        n++;
    }
    return n;
}
