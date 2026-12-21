/* ipc_guest_message.h - The linear-memory layout of one IPC message.
 *
 * ipc_recv_messages, ipc_try_recv_messages and ipc_last_message
 * (abi/hostcalls.yaml) write a received message into guest linear memory as the
 * guest's wasmos_ipc_message_t (src/libc/include/wasmos/api.h): eight 32-bit
 * words in the order type, request_id, arg0, arg1, arg2, arg3, source,
 * destination. The kernel's ipc_message_t orders its fields differently, so a
 * message is converted word by word, never copied as a struct. Both runtimes'
 * host-call bodies use this one definition. */
#ifndef WASMOS_IPC_GUEST_MESSAGE_H
#define WASMOS_IPC_GUEST_MESSAGE_H

#include <stdint.h>

#include "ipc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Size of one message in guest linear memory, in bytes. */
#define IPC_GUEST_MESSAGE_BYTES 32u

/* Write `msg` to `out` in the guest layout. `out` needs no alignment and must
 * have IPC_GUEST_MESSAGE_BYTES writable bytes; both supported architectures are
 * little-endian, as is WebAssembly linear memory. */
static inline void ipc_guest_message_write(uint8_t* out, const ipc_message_t* msg) {
    const uint32_t words[8] = {msg->type,
                               msg->request_id,
                               msg->arg0,
                               msg->arg1,
                               msg->arg2,
                               msg->arg3,
                               msg->source,
                               msg->destination};
    __builtin_memcpy(out, words, sizeof(words));
}

/* How many whole messages a guest buffer of `len` bytes holds: len / 32 when
 * `len` is a positive multiple of IPC_GUEST_MESSAGE_BYTES, else 0, which the
 * host calls refuse as WASMOS_INVAL. */
static inline uint32_t ipc_guest_message_capacity(int32_t len) {
    if (len <= 0 || ((uint32_t)len % IPC_GUEST_MESSAGE_BYTES) != 0u) {
        return 0u;
    }
    return (uint32_t)len / IPC_GUEST_MESSAGE_BYTES;
}

#ifdef __cplusplus
}
#endif

#endif /* WASMOS_IPC_GUEST_MESSAGE_H */
