/* link_ipc.c - wasm3 host functions for the kernel IPC layer.
 *
 * Split out of link.c so the shims are reachable from a host test; see
 * link_ipc.h for why that split exists. Behaviour is unchanged by the move.
 *
 * These are thin: they validate the guest's arguments, translate handles, and
 * call into ipc.c. The m3ApiRawFunction ABI is pure stack marshalling -- args
 * and the return value are slots in _sp -- so nothing here needs a live wasm3
 * runtime, which is what makes the host test possible.
 */
#include "capability.h"
#include "ipc.h"
#include "process.h"
#include "thread.h"
#include "wasmos_driver_abi.h"
#include "ipc_guest_message.h"
#include "wasm3/link_ipc.h"
#include "wasm3/shim.h"
#include "sched.h"

#include <stdint.h>
#include <string.h>

m3ApiRawFunction(wasmos_ipc_create_endpoint) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    uint32_t endpoint = IPC_ENDPOINT_NONE;

    preempt_safepoint();
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    int create_rc = ipc_endpoint_create(context_id, &endpoint);
    if (create_rc != IPC_OK) {
        m3ApiReturn(create_rc);
    }
    preempt_safepoint();
    m3ApiReturn((int32_t)endpoint);
}

m3ApiRawFunction(wasmos_ipc_endpoint_owner) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) uint32_t owner_context_id = 0;

    preempt_safepoint();
    if (endpoint < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    int owner_rc = ipc_endpoint_owner((uint32_t)endpoint, &owner_context_id);
    if (owner_rc != IPC_OK) {
        m3ApiReturn(owner_rc);
    }
    if (owner_context_id == 0) {
        m3ApiReturn(IPC_ERR_NOENT); /* kernel-owned reads as "not yours to see" */
    }
    preempt_safepoint();
    m3ApiReturn((int32_t)owner_context_id);
}

/* The answer is about the endpoint's owner at the time of the call; a kernel-owned
 * endpoint answers NOENT, as for ipc_endpoint_owner, rather than "holds all". */
m3ApiRawFunction(wasmos_ipc_endpoint_has_cap) {
    m3ApiReturnType(int32_t);
    m3ApiGetArg(int32_t, endpoint);
    m3ApiGetArg(int32_t, cap);
    uint32_t owner_context_id = 0;

    if (endpoint < 0 || cap < 0 || (uint32_t)cap >= CAPABILITY_KIND_COUNT) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    int owner_rc = ipc_endpoint_owner((uint32_t)endpoint, &owner_context_id);
    if (owner_rc != IPC_OK) {
        m3ApiReturn(owner_rc);
    }
    if (owner_context_id == 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    m3ApiReturn(capability_has(owner_context_id, (capability_kind_t)cap) ? 1 : 0);
}

m3ApiRawFunction(wasmos_ipc_peer_await) {
    m3ApiReturnType(int32_t);
    m3ApiGetArg(int32_t, waiter);
    m3ApiGetArg(int32_t, awaited);
    uint32_t context_id = 0;

    if (waiter < 0 || awaited < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    m3ApiReturn(ipc_peer_await(context_id, (uint32_t)waiter, (uint32_t)awaited));
}

m3ApiRawFunction(wasmos_ipc_send) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, destination_endpoint)
        m3ApiGetArg(int32_t, source_endpoint) m3ApiGetArg(int32_t, type)
            m3ApiGetArg(int32_t, request_id) m3ApiGetArg(int32_t, arg0) m3ApiGetArg(int32_t, arg1)
                m3ApiGetArg(int32_t, arg2) m3ApiGetArg(int32_t, arg3) uint32_t context_id = 0;
    ipc_message_t req;

    preempt_safepoint();
    if (destination_endpoint < 0 || source_endpoint < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }

    req.type = (uint32_t)type;
    req.source = (uint32_t)source_endpoint;
    req.destination = (uint32_t)destination_endpoint;
    req.request_id = (uint32_t)request_id;
    req.arg0 = (uint32_t)arg0;
    req.arg1 = (uint32_t)arg1;
    req.arg2 = (uint32_t)arg2;
    req.arg3 = (uint32_t)arg3;

    int rc = ipc_send_from(context_id, (uint32_t)destination_endpoint, &req);
    preempt_safepoint();
    m3ApiReturn(rc);
}

/* Record the message just dequeued into `slot`: the slot becomes valid and, for an FS
 * request type, the sender's context goes into the FS peer slot. */
static void wasm_ipc_note_received(uint32_t pid, wasm_ipc_last_slot_t* slot) {
    slot->valid = 1;
    wasm_fs_peer_slot_t* peer = wasm_fs_peer_slot_for_pid(pid);
    if (peer && slot->message.type >= FS_IPC_OPEN_REQ &&
        slot->message.type <= FS_IPC_READ_APP_REQ) {
        uint32_t owner_context = 0;
        int owner_rc = ipc_endpoint_owner(slot->message.source, &owner_context);
        if (owner_rc == IPC_OK && owner_context != 0) {
            peer->valid = 1;
            peer->peer_context_id = owner_context;
        } else {
            peer->valid = 0;
            peer->peer_context_id = 0;
        }
    }
}

/* Dequeue one message from `endpoint` into the calling process's last-message slot.
 * With `block`, sleep in sched_event_wait until one arrives, marking the process ready
 * on the first wait unless it requires an explicit ready handshake (the sync-spawn
 * contract for WASM children); a spurious wake honours a pending reschedule and
 * re-blocks rather than returning. Returns 1 when a message was stored, 0 when `block`
 * is clear and the queue was empty, IPC_ERR_INVALID for a negative handle,
 * IPC_ERR_NOENT with no current process or slot, otherwise the transport's code. */
static int wasm_ipc_receive_one(int32_t endpoint, int block) {
    uint32_t context_id = 0;
    uint32_t pid = process_current_pid();
    wasm_ipc_last_slot_t* slot;
    process_t* process;
    int rc;

    if (endpoint < 0) {
        return IPC_ERR_INVALID;
    }
    if (current_process_context(&context_id) != 0) {
        return IPC_ERR_NOENT;
    }
    slot = wasm_ipc_slot_for_pid(pid);
    if (!slot) {
        return IPC_ERR_NOENT;
    }
    if (!block) {
        preempt_safepoint();
        rc = ipc_recv_for(context_id, (uint32_t)endpoint, &slot->message);
        if (rc == IPC_EMPTY) {
            return 0;
        }
        if (rc != IPC_OK) {
            return rc;
        }
        wasm_ipc_note_received(pid, slot);
        preempt_safepoint();
        return 1;
    }

    process = process_get(pid);
    if (!process) {
        return IPC_ERR_NOENT;
    }
    process->in_hostcall = 1;
    preempt_safepoint();
    for (;;) {
        process->block_reason = PROCESS_BLOCK_IPC;
        if (!process->ready && !process->require_explicit_ready) {
            process_notify_ready(process);
        }
        rc = ipc_recv_blocking_for(context_id, (uint32_t)endpoint, &slot->message);
        if (rc == IPC_EMPTY) {
            preempt_safepoint();
            continue;
        }
        process->block_reason = PROCESS_BLOCK_NONE;
        process->in_hostcall = 0;
        if (rc != IPC_OK) {
            return rc;
        }
        wasm_ipc_note_received(pid, slot);
        preempt_safepoint();
        return 1;
    }
}

m3ApiRawFunction(wasmos_ipc_select_one) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint)
        m3ApiReturn(wasm_ipc_receive_one(endpoint, 1));
}

m3ApiRawFunction(wasmos_ipc_drain) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint)
        m3ApiReturn(wasm_ipc_receive_one(endpoint, 0));
}

/* The first message is received with `block`; the rest only while more are already
 * queued, so a batch never waits for a second message. `out` lies in linear memory,
 * which never relocates (docs/architecture/31-warp-ring3-implementation.md §15), so
 * it stays valid while the first receive blocks. */
int32_t wasm_ipc_recv_into(int32_t endpoint, uint8_t* out, int32_t len, int block) {
    uint32_t capacity = ipc_guest_message_capacity(len);
    wasm_ipc_last_slot_t* slot;
    uint32_t count = 0;
    int rc;

    if (endpoint < 0) {
        return IPC_ERR_INVALID;
    }
    if (capacity == 0u) {
        return WASMOS_INVAL;
    }
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    rc = wasm_ipc_receive_one(endpoint, block);
    if (rc <= 0) {
        return rc;
    }
    slot = wasm_ipc_slot_for_pid(process_current_pid());
    for (;;) {
        ipc_guest_message_write(out + count * IPC_GUEST_MESSAGE_BYTES, &slot->message);
        count++;
        if (count == capacity || wasm_ipc_receive_one(endpoint, 0) <= 0) {
            return (int32_t)count;
        }
    }
}

int32_t wasm_ipc_last_message_into(uint8_t* out) {
    wasm_ipc_last_slot_t* slot = wasm_ipc_slot_for_pid(process_current_pid());
    if (!out) {
        return WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (!slot || !slot->valid) {
        return IPC_ERR_NOENT;
    }
    ipc_guest_message_write(out, &slot->message);
    return 0;
}

/* hostcalls.yaml `ipc_recv_messages` / `ipc_try_recv_messages`. A `len` that holds no
 * whole message is refused before the range is checked; an `out` range outside linear
 * memory traps the module via m3ApiCheckMem. */
m3ApiRawFunction(wasmos_ipc_recv_messages) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) m3ApiGetArgMem(uint8_t*, out)
        m3ApiGetArg(int32_t, len) if (ipc_guest_message_capacity(len) == 0u) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(out, (uint32_t)len);
    m3ApiReturn(wasm_ipc_recv_into(endpoint, out, len, 1));
}

m3ApiRawFunction(wasmos_ipc_try_recv_messages) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) m3ApiGetArgMem(uint8_t*, out)
        m3ApiGetArg(int32_t, len) if (ipc_guest_message_capacity(len) == 0u) {
        m3ApiReturn(WASMOS_INVAL);
    }
    m3ApiCheckMem(out, (uint32_t)len);
    m3ApiReturn(wasm_ipc_recv_into(endpoint, out, len, 0));
}

/* hostcalls.yaml `ipc_select_wait_recv`: the wait of wasmos_sys_select_wait /
 * wasmos_sys_select_wait_timeout, then a non-blocking receive from `endpoint` alone.
 * An untimed wait whose wake finds the set empty (another receiver took the message)
 * waits again; a timed one reports the timeout. An `out` range outside linear memory
 * traps the module via m3ApiCheckMem, as for ipc_recv_messages; `out` lies in linear
 * memory, which never relocates, so the range checked before the wait is the one
 * written after it. */
m3ApiRawFunction(wasmos_ipc_select_wait_recv) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, select_id) m3ApiGetArg(int32_t, endpoint)
        m3ApiGetArgMem(uint8_t*, out) m3ApiGetArg(int32_t, len) m3ApiGetArg(int32_t, timeout_ms)
            uint32_t context_id = 0;
    uint32_t ready_ep = IPC_ENDPOINT_NONE;
    if (ipc_guest_message_capacity(len) == 0u || timeout_ms < 0) {
        m3ApiReturn(WASMOS_INVAL);
    }
    if (select_id <= 0 || endpoint < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    m3ApiCheckMem(out, (uint32_t)len);
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    for (;;) {
        int rc = ipc_select_wait((uint32_t)select_id, context_id, &ready_ep, (uint32_t)timeout_ms);
        if (rc == IPC_OK) {
            break;
        }
        if (rc != IPC_EMPTY) {
            m3ApiReturn(rc);
        }
        if (timeout_ms != 0) {
            m3ApiReturn(IPC_ERR_TIMEOUT);
        }
        preempt_safepoint();
    }
    m3ApiReturn(wasm_ipc_recv_into(endpoint, out, len, 0));
}

/* hostcalls.yaml `ipc_last_message`; an `out` outside linear memory traps the module
 * via m3ApiCheckMem. */
m3ApiRawFunction(wasmos_ipc_last_message) {
    m3ApiReturnType(int32_t) m3ApiGetArgMem(uint8_t*, out)
        m3ApiCheckMem(out, IPC_GUEST_MESSAGE_BYTES);
    m3ApiReturn(wasm_ipc_last_message_into(out));
}

m3ApiRawFunction(wasmos_sys_select_create) {
    m3ApiReturnType(int32_t) uint32_t context_id = 0;
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    uint32_t select_id = 0;
    int rc = ipc_select_create(context_id, &select_id);
    if (rc != IPC_OK) {
        m3ApiReturn(rc);
    }
    m3ApiReturn((int32_t)select_id);
}

m3ApiRawFunction(wasmos_sys_select_add) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, select_id) m3ApiGetArg(int32_t, endpoint_id)
        uint32_t context_id = 0;
    if (select_id <= 0 || endpoint_id < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    int rc = ipc_select_add((uint32_t)select_id, (uint32_t)endpoint_id, context_id);
    m3ApiReturn(rc == IPC_OK ? 0 : rc);
}

m3ApiRawFunction(wasmos_sys_select_wait) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, select_id) uint32_t context_id = 0;
    if (select_id <= 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    uint32_t ready_ep = IPC_ENDPOINT_NONE;
    for (;;) {
        int rc = ipc_select_wait((uint32_t)select_id, context_id, &ready_ep, 0);
        if (rc == IPC_OK) {
            m3ApiReturn((int32_t)ready_ep);
        }
        if (rc == IPC_EMPTY) {
            /* Spurious wake — re-block, but honour pending reschedule first. */
            preempt_safepoint();
            continue;
        }
        m3ApiReturn(rc);
    }
}

/* Timed select wait: block until a watched endpoint is ready OR timeout_ms
 * elapses. Returns the ready endpoint id (>= 0), IPC_ERR_TIMEOUT when the
 * window elapsed without anything becoming ready (poll and retry), or the
 * transport code on error. Does NOT loop on IPC_EMPTY. */
m3ApiRawFunction(wasmos_sys_select_wait_timeout) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, select_id) m3ApiGetArg(int32_t, timeout_ms)
        uint32_t context_id = 0;
    if (select_id <= 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    uint32_t ready_ep = IPC_ENDPOINT_NONE;
    int rc = ipc_select_wait(
        (uint32_t)select_id, context_id, &ready_ep, (uint32_t)(timeout_ms < 0 ? 0 : timeout_ms));
    if (rc == IPC_OK) {
        m3ApiReturn((int32_t)ready_ep);
    }
    if (rc == IPC_EMPTY) {
        m3ApiReturn(IPC_ERR_TIMEOUT); /* window elapsed, or a spurious wake */
    }
    m3ApiReturn(rc);
}

m3ApiRawFunction(wasmos_sys_select_destroy) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, select_id) uint32_t context_id = 0;
    if (select_id <= 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    ipc_select_destroy((uint32_t)select_id, context_id);
    m3ApiReturn(0);
}

m3ApiRawFunction(wasmos_ipc_notify) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, endpoint) uint32_t context_id = 0;

    preempt_safepoint();
    if (endpoint < 0) {
        m3ApiReturn(IPC_ERR_INVALID);
    }
    if (current_process_context(&context_id) != 0) {
        m3ApiReturn(IPC_ERR_NOENT);
    }
    int rc = ipc_notify_from(context_id, (uint32_t)endpoint);
    rc = (rc == IPC_OK) ? 0 : rc;
    preempt_safepoint();
    m3ApiReturn(rc);
}

m3ApiRawFunction(wasmos_ipc_last_field) {
    m3ApiReturnType(int32_t) m3ApiGetArg(int32_t, field) uint32_t pid = process_current_pid();
    wasm_ipc_last_slot_t* slot = wasm_ipc_slot_for_pid(pid);

    if (!slot || !slot->valid) {
        /* No message has been received on this process yet. A field value can
         * itself be -1, so this stays a distinct code rather than folding into
         * the value space. */
        m3ApiReturn(IPC_ERR_NOENT);
    }

    switch ((uint32_t)field) {
    case WASMOS_IPC_FIELD_TYPE:
        m3ApiReturn((int32_t)slot->message.type);
    case WASMOS_IPC_FIELD_REQUEST_ID:
        m3ApiReturn((int32_t)slot->message.request_id);
    case WASMOS_IPC_FIELD_ARG0:
        m3ApiReturn((int32_t)slot->message.arg0);
    case WASMOS_IPC_FIELD_ARG1:
        m3ApiReturn((int32_t)slot->message.arg1);
    case WASMOS_IPC_FIELD_SOURCE:
        m3ApiReturn((int32_t)slot->message.source);
    case WASMOS_IPC_FIELD_DESTINATION:
        m3ApiReturn((int32_t)slot->message.destination);
    case WASMOS_IPC_FIELD_ARG2:
        m3ApiReturn((int32_t)slot->message.arg2);
    case WASMOS_IPC_FIELD_ARG3:
        m3ApiReturn((int32_t)slot->message.arg3);
    default:
        m3ApiReturn(IPC_ERR_INVALID); /* not a field id */
    }
}
