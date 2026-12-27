/* link_ipc.cpp - WARP host calls for the kernel IPC layer.
 *
 * A separate translation unit from link.cpp so these shims are reachable from a
 * host test; see link_ipc.h for the seam and for the per-pid slot accessors
 * link.cpp owns.
 */
#include <cstdint>

extern "C" {
#include "capability.h"
#include "ipc.h"
#include "klog.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "wasmos_driver_abi.h"
}

#include "ipc_guest_message.h"
#include "warp/link_ipc.h"

uint32_t warp_ipc_create_endpoint(void* ctx_) {
    uint32_t context_id = 0, endpoint = IPC_ENDPOINT_NONE;
    (void)ctx_;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    int create_rc = ipc_endpoint_create(context_id, &endpoint);
    if (create_rc != IPC_OK)
        return (uint32_t)create_rc;
    return endpoint;
}

uint32_t warp_ipc_endpoint_owner(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t owner = 0;
    if ((int32_t)endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    int owner_rc = ipc_endpoint_owner(endpoint, &owner);
    if (owner_rc != IPC_OK)
        return (uint32_t)owner_rc;
    if (!owner)
        return (uint32_t)IPC_ERR_NOENT; /* kernel-owned reads as "not yours to see" */
    return owner;
}

/* The answer is about the endpoint's owner at the time of the call; a kernel-owned
 * endpoint answers NOENT, as for ipc_endpoint_owner, rather than "holds all". */
uint32_t warp_ipc_endpoint_has_cap(uint32_t endpoint, uint32_t cap, void* ctx_) {
    (void)ctx_;
    uint32_t owner = 0;
    if ((int32_t)endpoint < 0 || cap >= CAPABILITY_KIND_COUNT)
        return (uint32_t)IPC_ERR_INVALID;
    int owner_rc = ipc_endpoint_owner(endpoint, &owner);
    if (owner_rc != IPC_OK)
        return (uint32_t)owner_rc;
    if (!owner)
        return (uint32_t)IPC_ERR_NOENT;
    return capability_has(owner, (capability_kind_t)cap) ? 1u : 0u;
}

uint32_t warp_ipc_peer_await(uint32_t waiter, uint32_t awaited, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)waiter < 0 || (int32_t)awaited < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    return (uint32_t)ipc_peer_await(context_id, waiter, awaited);
}

/* Negative handles are rejected before the cast. Casting first would turn a
 * malformed argument into IPC_ENDPOINT_NONE and report whatever the transport
 * then said about it. */
uint32_t warp_ipc_send(uint32_t dest, uint32_t src, uint32_t type, uint32_t req_id, uint32_t a0,
                       uint32_t a1, uint32_t a2, uint32_t a3, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)dest < 0 || (int32_t)src < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    ipc_message_t msg;
    msg.type = type;
    msg.source = src;
    msg.destination = dest;
    msg.request_id = req_id;
    msg.arg0 = a0;
    msg.arg1 = a1;
    msg.arg2 = a2;
    msg.arg3 = a3;
    return (uint32_t)ipc_send_from(context_id, dest, &msg);
}

/* Record the message just dequeued into `slot`: the slot becomes valid and, for an FS
 * request type, the sender's context goes into the FS peer slot. */
static void warp_ipc_note_received(uint32_t pid, WarpIpcLastSlot* slot) {
    slot->valid = 1;
    WarpFsPeerSlot* peer = warp_fs_peer_slot_for_pid(pid);
    if (peer && slot->message.type >= FS_IPC_OPEN_REQ &&
        slot->message.type <= FS_IPC_READ_APP_REQ) {
        uint32_t owner_context = 0;
        if (ipc_endpoint_owner(slot->message.source, &owner_context) == IPC_OK &&
            owner_context != 0) {
            peer->valid = 1;
            peer->peer_context_id = owner_context;
        } else {
            peer->valid = 0;
            peer->peer_context_id = 0;
        }
    }
}

static void warp_ipc_trace_received(process_t* process, uint32_t pid, uint32_t endpoint,
                                    const ipc_message_t* m) {
    if (!warp_dbg_ipc_trace_process(process)) {
        return;
    }
    klog_printf("[dbg-r3-ipc] recv pid=%u ep=%u type=0x%x req=%u src=%u dst=%u a0=0x%x a1=0x%x "
                "a2=0x%x a3=0x%x\n",
                pid,
                endpoint,
                m->type,
                m->request_id,
                m->source,
                m->destination,
                m->arg0,
                m->arg1,
                m->arg2,
                m->arg3);
}

/* Dequeue one message from `endpoint` into the calling process's last-message slot.
 * With `block`, park the caller in the scheduler (PROCESS_BLOCK_IPC) until one
 * arrives, marking it ready on the first wait unless it requires an explicit ready
 * handshake; a spurious wake yields and re-blocks rather than returning. Returns 1
 * when a message was stored, 0 when `block` is clear and the queue was empty,
 * IPC_ERR_INVALID for a negative handle, IPC_ERR_NOENT with no current process or
 * slot, otherwise the transport's code. */
static int warp_ipc_receive_one(uint32_t endpoint, int block) {
    uint32_t context_id = 0;
    uint32_t pid = process_current_pid();

    if ((int32_t)endpoint < 0) {
        return IPC_ERR_INVALID;
    }
    if (warp_current_context_id(&context_id) != 0) {
        return IPC_ERR_NOENT;
    }
    WarpIpcLastSlot* slot = warp_ipc_slot_for_pid(pid);
    if (!slot) {
        return IPC_ERR_NOENT;
    }
    if (!block) {
        int rc = ipc_recv_for(context_id, endpoint, &slot->message);
        if (rc == IPC_EMPTY) {
            return 0;
        }
        if (rc != IPC_OK) {
            return rc;
        }
        warp_ipc_note_received(pid, slot);
        warp_ipc_trace_received(process_get(pid), pid, endpoint, &slot->message);
        return 1;
    }

    process_t* process = process_get(pid);
    if (!process) {
        return IPC_ERR_NOENT;
    }
    process->in_hostcall = 1;
    for (;;) {
        process->block_reason = PROCESS_BLOCK_IPC;
        if (!process->ready && !process->require_explicit_ready) {
            process_notify_ready(process);
        }

        int rc = ipc_recv_blocking_for(context_id, endpoint, &slot->message);
        if (rc == IPC_EMPTY) {
            /* Spurious wake — another waiter claimed the message first.  Yield
             * so the scheduler can clear need_resched; without this the
             * in_hostcall guard in process_preempt_from_irq prevents timer
             * preemption and triggers the watchdog stall detector. */
            process_yield(PROCESS_RUN_YIELDED);
            continue;
        }
        process->block_reason = PROCESS_BLOCK_NONE;
        process->in_hostcall = 0;
        if (rc != IPC_OK) {
            return rc;
        }
        warp_ipc_note_received(pid, slot);
        warp_ipc_trace_received(process, pid, endpoint, &slot->message);
        return 1;
    }
}

uint32_t warp_ipc_select_one(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    return (uint32_t)warp_ipc_receive_one(endpoint, 1);
}

uint32_t warp_ipc_drain(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    return (uint32_t)warp_ipc_receive_one(endpoint, 0);
}

uint32_t warp_ipc_recv_first(uint32_t endpoint, int32_t len, int block) {
    if ((int32_t)endpoint < 0) {
        return (uint32_t)IPC_ERR_INVALID;
    }
    if (ipc_guest_message_capacity(len) == 0u) {
        return (uint32_t)WASMOS_INVAL;
    }
    return (uint32_t)warp_ipc_receive_one(endpoint, block);
}

/* Only messages already queued are taken, so the batch never waits after the first. */
uint32_t warp_ipc_recv_rest(uint32_t endpoint, uint8_t* out, int32_t len) {
    uint32_t capacity = ipc_guest_message_capacity(len);
    WarpIpcLastSlot* slot = warp_ipc_slot_for_pid(process_current_pid());
    uint32_t count = 0;
    for (;;) {
        ipc_guest_message_write(out + count * IPC_GUEST_MESSAGE_BYTES, &slot->message);
        count++;
        if (count == capacity || warp_ipc_receive_one(endpoint, 0) <= 0) {
            return count;
        }
    }
}

uint32_t warp_ipc_recv_into(uint32_t endpoint, uint8_t* out, int32_t len, int block) {
    if (!out && (int32_t)endpoint >= 0 && ipc_guest_message_capacity(len) != 0u) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    uint32_t rc = warp_ipc_recv_first(endpoint, len, block);
    if ((int32_t)rc <= 0) {
        return rc;
    }
    return warp_ipc_recv_rest(endpoint, out, len);
}

uint32_t warp_ipc_last_message_into(uint8_t* out) {
    WarpIpcLastSlot* slot = warp_ipc_slot_for_pid(process_current_pid());
    if (!out) {
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    }
    if (!slot || !slot->valid) {
        return (uint32_t)IPC_ERR_NOENT;
    }
    ipc_guest_message_write(out, &slot->message);
    return 0;
}

uint32_t warp_ipc_notify(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    return (uint32_t)ipc_notify_from(context_id, endpoint);
}

uint32_t warp_ipc_notification_create_into(uint8_t* out) {
    uint32_t context_id = 0, endpoint = IPC_ENDPOINT_NONE;
    if (!out)
        return (uint32_t)WASMOS_ERR_KERNEL_BAD_POINTER;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    int rc = ipc_notification_create(context_id, &endpoint);
    if (rc != IPC_OK)
        return (uint32_t)rc;
    __builtin_memcpy(out, &endpoint, sizeof(endpoint));
    return 0;
}

uint32_t warp_ipc_notify_grant(uint32_t endpoint, uint32_t grantee_endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)endpoint < 0 || (int32_t)grantee_endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    return (uint32_t)ipc_notify_grant(context_id, endpoint, grantee_endpoint);
}

uint32_t warp_ipc_notify_revoke(uint32_t endpoint, uint32_t grantee_context, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    return (uint32_t)ipc_notify_revoke(context_id, endpoint, grantee_context);
}

uint32_t warp_ipc_notification_take(uint32_t endpoint, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0, count = 0;
    if ((int32_t)endpoint < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    int rc = ipc_notification_take(context_id, endpoint, &count);
    if (rc != IPC_OK)
        return (uint32_t)rc;
    return count > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : count;
}

uint32_t warp_ipc_last_field(uint32_t field, void* ctx_) {
    (void)ctx_;
    uint32_t pid = process_current_pid();
    WarpIpcLastSlot* slot = warp_ipc_slot_for_pid(pid);
    process_t* proc = process_get(pid);
    uint32_t value = 0;
    if (!slot || !slot->valid)
        /* No message received yet. A field value can itself be -1, so this is a
         * distinct code rather than a magic value in the field's own space. */
        return (uint32_t)IPC_ERR_NOENT;
    switch (field) {
    case 0:
        value = slot->message.type;
        break;
    case 1:
        value = slot->message.request_id;
        break;
    case 2:
        value = slot->message.arg0;
        break;
    case 3:
        value = slot->message.arg1;
        break;
    case 4:
        value = slot->message.source;
        break;
    case 5:
        value = slot->message.destination;
        break;
    case 6:
        value = slot->message.arg2;
        break;
    case 7:
        value = slot->message.arg3;
        break;
    default:
        return (uint32_t)IPC_ERR_INVALID; /* not a field id */
    }
    if (warp_dbg_ipc_trace_process(proc)) {
        klog_printf("[dbg-r3-ipc] last pid=%u field=%u value=0x%x\n", pid, field, value);
    }
    return value;
}

uint32_t warp_ipc_select_create(void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0, sel_id = 0;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    int create_rc = ipc_select_create(context_id, &sel_id);
    if (create_rc != IPC_OK)
        return (uint32_t)create_rc;
    return sel_id;
}

uint32_t warp_ipc_select_add(uint32_t sel_id, uint32_t ep_id, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)sel_id <= 0 || (int32_t)ep_id < 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    int rc = ipc_select_add(sel_id, ep_id, context_id);
    return (uint32_t)(rc == IPC_OK ? 0 : rc);
}

uint32_t warp_ipc_select_wait(uint32_t sel_id, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)sel_id <= 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    uint32_t ready = IPC_ENDPOINT_NONE;
    for (;;) {
        int rc = ipc_select_wait(sel_id, context_id, &ready, 0);
        if (rc == IPC_OK)
            return ready;
        if (rc != IPC_EMPTY)
            return (uint32_t)rc;
    }
}

/* Timed select wait: block until a watched endpoint is ready OR timeout_ms
 * elapses. Returns the ready endpoint id (>= 0), IPC_ERR_TIMEOUT when the
 * window elapsed without anything becoming ready (poll and retry), or the
 * transport code on error. Unlike warp_ipc_select_wait this does NOT loop on
 * IPC_EMPTY, so a deadline reliably returns control. */
uint32_t warp_ipc_select_wait_timeout(uint32_t sel_id, uint32_t timeout_ms, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)sel_id <= 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    uint32_t ready = IPC_ENDPOINT_NONE;
    int rc = ipc_select_wait(sel_id, context_id, &ready, timeout_ms);
    if (rc == IPC_OK)
        return ready;
    if (rc == IPC_EMPTY)
        return (uint32_t)IPC_ERR_TIMEOUT; /* window elapsed, or a spurious wake */
    return (uint32_t)rc;
}

uint32_t warp_ipc_select_destroy(uint32_t sel_id, void* ctx_) {
    (void)ctx_;
    uint32_t context_id = 0;
    if ((int32_t)sel_id <= 0)
        return (uint32_t)IPC_ERR_INVALID;
    if (warp_current_context_id(&context_id) != 0)
        return (uint32_t)IPC_ERR_NOENT;
    ipc_select_destroy(sel_id, context_id);
    return 0;
}
