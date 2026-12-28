/* fs_chan_host.h - a stub fs-manager for host tests of the fs clients (libc's
 * file calls, the shell's file jobs), over chan_loop_host.c's process and
 * chan_sim.c's simulated kernel.
 *
 * The stub is a chan_sim party with its own context and message endpoint. It
 * serves the fs protocol (CHAN_PROTOCOL_FS) on completion channels with the
 * loop-less service core, the records of docs/architecture/33-completion-
 * ports.md, "Request payloads", and the completion encoding of "Completion
 * encoding", over a small table of in-memory files. It takes its turn at
 * every park of the process (g_host_step).
 *
 * Its endpoint's message queue is held full: every plain-IPC send to it is
 * refused WASMOS_FULL and counted in g_fsh_plain_sends, the state a flood of
 * other clients leaves fs-manager in (#1062). A client that reaches it only
 * through a channel never meets the refusal.
 *
 * The host calls an fs client reaches beyond chan_loop_host.c are here too:
 * the transfer-buffer calls over chan_sim's objects (the process as owner),
 * wasmos_fs_endpoint (the stub's endpoint), wasmos_ipc_peer_await, a
 * wasmos_sched_yield that counts into g_fsh_yields, and console calls that
 * write nowhere. */
#ifndef WASMOS_TEST_FS_CHAN_HOST_H
#define WASMOS_TEST_FS_CHAN_HOST_H

#include <stdint.h>

#include "chan_loop_host.h"

/* The stub fs-manager's context. */
#define FSH_CTX 2u
/* Files the stub holds, and descriptors it hands out. */
#define FSH_FILES 8
#define FSH_FDS 16

typedef struct {
    char name[64];
    uint8_t* data;
    uint32_t size;
    int live;
} fsh_file_t;

/* Plain-IPC sends to the stub's endpoint, each refused WASMOS_FULL. */
extern int g_fsh_plain_sends;
/* wasmos_sched_yield calls of the process. */
extern int g_fsh_yields;
/* Channels the stub accepted, and requests it completed, per opcode
 * FS_IPC_* - FS_IPC_OPEN_REQ (abi/opcodes.yaml). */
extern int g_fsh_opens;
extern int g_fsh_served[64];
/* What wasmos_xfer_buffer_size reports (the kernel's transfer chunk). */
extern int32_t g_fsh_xfer_size;

/* A fresh kernel (host_reset) with the stub serving and an empty file table. */
void fsh_reset(void);
/* The stub's message endpoint: what wasmos_fs_endpoint returns. */
uint32_t fsh_endpoint(void);
/* Create or replace file `name` with `size` bytes of `data`. */
void fsh_file_set(const char* name, const void* data, uint32_t size);
/* File `name`, or NULL. */
const fsh_file_t* fsh_file(const char* name);

#endif /* WASMOS_TEST_FS_CHAN_HOST_H */
