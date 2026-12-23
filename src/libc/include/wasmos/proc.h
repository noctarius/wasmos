/* proc.h - process-manager IPC helpers */
#ifndef WASMOS_LIBC_WASMOS_PROC_H
#define WASMOS_LIBC_WASMOS_PROC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pack a service/process name (up to 16 chars) into four int32 IPC args, 4
 * little-endian bytes per word. Longer names are truncated, shorter ones
 * zero-padded, and no terminator is transmitted. A NULL `name` yields four zero
 * words; a NULL `out_args` is a no-op. Same encoding as
 * wasmos_ipc_pack_name16. */
static inline void wasmos_proc_pack_name16(const char* name, int32_t out_args[4]) {
    uint32_t packed[4] = {0, 0, 0, 0};
    if (!out_args) {
        return;
    }
    if (name) {
        for (uint32_t i = 0; name[i] && i < 16u; ++i) {
            uint32_t slot = i / 4u;
            uint32_t shift = (i % 4u) * 8u;
            packed[slot] |= ((uint32_t)(uint8_t)name[i]) << shift;
        }
    }
    out_args[0] = (int32_t)packed[0];
    out_args[1] = (int32_t)packed[1];
    out_args[2] = (int32_t)packed[2];
    out_args[3] = (int32_t)packed[3];
}

#ifdef __cplusplus
}
#endif

#endif
