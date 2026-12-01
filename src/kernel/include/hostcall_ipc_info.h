#ifndef WASMOS_KERNEL_HOSTCALL_IPC_INFO_H
#define WASMOS_KERNEL_HOSTCALL_IPC_INFO_H

#include <stdint.h>

/*
 * hostcall_ipc_info.h — the bodies of the ipc_endpoint_next and
 * ipc_endpoint_contacts host calls (abi/hostcalls.yaml), shared by the WARP and
 * wasm3 wrappers, which only resolve guest pointers.
 */

/* The guest record wasmos_ipc_endpoint_info_t (src/libc/include/wasmos/api.h),
 * field for field. Changing either side without the other misreads the record.
 * It is ipc_endpoint_info_t with the owner named by pid instead of context,
 * since a pid is what a guest can name; owner_pid is 0 for a kernel-owned
 * endpoint and for one whose owner is being reaped. */
typedef struct {
    uint32_t id;
    uint32_t owner_pid;
    uint32_t type;
    uint32_t queued;
    uint32_t notify_count;
    uint32_t waiters;
    uint32_t watched;
    uint32_t contact_count;
    uint32_t refused_count;
    uint32_t pending_hangups;
} hostcall_ipc_endpoint_info_t;

/* Describe the next endpoint after `after` owned by process `pid` (0 = any).
 * Returns WASMOS_OK, WASMOS_NOENT past the last one, or
 * WASMOS_ERR_KERNEL_NO_SUCH_PROCESS. `out` is kernel memory. */
int32_t hostcall_ipc_endpoint_next(uint32_t after, uint32_t pid, hostcall_ipc_endpoint_info_t* out);

/* Copy up to `cap` of `endpoint`'s hangup destinations, skipping `start`, into
 * `out`, and return how many it has in total, or WASMOS_NOENT. `out` may be
 * guest memory: it is written only with no lock held. */
int32_t hostcall_ipc_endpoint_contacts(uint32_t endpoint, uint32_t start, uint32_t* out,
                                       uint32_t cap);

#endif
