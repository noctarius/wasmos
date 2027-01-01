/* net_stack_class.h - net-stack's class requests to the process manager:
 * SVC_IPC_SUBSCRIBE_CLASS_REQ and SVC_IPC_LOOKUP_CLASS_REQ for one service
 * class, sent through a native event loop (class-based discovery,
 * docs/architecture/09-process-and-ipc.md; argument layout, abi/opcodes.yaml).
 *
 * The class name travels in a transfer buffer net-stack owns, as the client of
 * the exchange (docs/architecture/12-dma-transfers.md); PM writes a lookup's
 * entry into the same buffer. A request holds its buffer from the send until
 * its reply, and net_stack_class_done releases it then. Single-threaded: each
 * entry point runs on the owner's loop. */
#ifndef NET_STACK_CLASS_H
#define NET_STACK_CLASS_H

#include <stdint.h>

#include "wasmos/libsys_native.h"

typedef struct {
    uint32_t buffer_id; /* the held buffer; 0 when none is held */
    uint8_t* buffer;
    uint8_t pending; /* sent, and its reply has not arrived */
} net_stack_class_req_t;

/* Send `opcode` (SVC_IPC_SUBSCRIBE_CLASS_REQ or SVC_IPC_LOOKUP_CLASS_REQ) for
 * the class `name` (NUL-terminated, at most WASMOS_SVC_CLASS_MAX bytes with
 * the NUL) from `source_ep` to PM's `pm_ep` on `loop`; `on_reply` runs with
 * the reply. A subscription names `subscriber_ep` for the class events; a
 * lookup asks for one entry. Returns 0 with the request pending, or a code
 * (WASMOS_AGAIN: one is pending already; WASMOS_INVAL: a bad argument;
 * WASMOS_NOMEM: no buffer; the send's own code) with nothing pending and no
 * buffer held, so a later call sends it afresh. */
int32_t net_stack_class_send(net_stack_class_req_t* req, wasmos_driver_api_t* api,
                             wasmos_sys_native_event_loop_t* loop, uint32_t pm_ep,
                             uint32_t source_ep, uint32_t opcode, uint32_t subscriber_ep,
                             const char* name,
                             void (*on_reply)(void* user, const nd_ipc_message_t* reply));

/* The reply arrived (or will not): the request is no longer pending and its
 * buffer is released. A lookup's caller reads the entry from `buffer` first. */
void net_stack_class_done(net_stack_class_req_t* req, wasmos_driver_api_t* api);

#endif /* NET_STACK_CLASS_H */
