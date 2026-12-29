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
 * READDIR lists the stub's live files, in table order, as a backend's chunk
 * (wasmos/fs_listing.h): whole lines up to the request's result_max, the
 * cursor to go on from, and WASMOS_ERR_FS_SPAN_TOO_SMALL when not even the next
 * line fits.
 *
 * The stub can end (fsh_end, or at the next channel offer or request), and be
 * registered again at a new endpoint (fsh_restart); a file can be a stream
 * whose READs wait for input (fsh_file_stream, fsh_type), one at a time: a
 * second READ of the stream while one waits completes WASMOS_ERR_FS_BUSY, as
 * sysfs answers it; the next request can be failed with a code
 * (fsh_fail_next).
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

/* The stub fs-manager's context; a restarted stub takes the next one. */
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
/* Channels the stub dropped (their close, or the client's end). */
extern int g_fsh_drops;
/* When nonzero, the next wasmos_xfer_buffer_acquire of the process fails with
 * this code (and clears it). */
extern int32_t g_fsh_acquire_fail;
/* When rc is nonzero, every wasmos_xfer_buffer_acquire of at least `size`
 * bytes fails with rc, until fsh_reset. */
typedef struct {
    int32_t size;
    int32_t rc;
} fsh_acquire_fail_t;
extern fsh_acquire_fail_t g_fsh_acquire_fail_at_least;
/* Requests the stub received, answered or not. */
extern int g_fsh_requests;
/* What wasmos_xfer_buffer_size reports (the kernel's transfer chunk). */
extern int32_t g_fsh_xfer_size;
/* The last request the stub received, answered or not: its opcode, its
 * result_max, and its payload (at most FSH_PAYLOAD_MAX bytes of it). */
#define FSH_PAYLOAD_MAX 4096u
extern uint32_t g_fsh_last_opcode;
extern uint32_t g_fsh_last_length;
extern uint32_t g_fsh_last_result_max;
extern uint8_t g_fsh_last_payload[FSH_PAYLOAD_MAX];

/* A fresh kernel (host_reset) with the stub serving and an empty file table. */
void fsh_reset(void);
/* The stub's message endpoint: what wasmos_fs_endpoint returns. */
uint32_t fsh_endpoint(void);
/* Create or replace file `name` with `size` bytes of `data`. */
void fsh_file_set(const char* name, const void* data, uint32_t size);
/* File `name`, or NULL. */
const fsh_file_t* fsh_file(const char* name);
/* Make file `name` (created empty if missing) a stream: a READ that finds no
 * byte past its position waits until fsh_type gives it some. */
void fsh_file_stream(const char* name);
/* Append `n` bytes to the stream file `name`, completing the READ that waits
 * on it with what it can take. */
void fsh_type(const char* name, const void* bytes, uint32_t n);
/* fs-manager ends now: its context dies (chan_sim's sim_kill), hanging up its
 * channels and every endpoint that awaits it. */
void fsh_end(void);
/* fs-manager ends at its turn after it accepts the next channel, or after it
 * receives the next request, leaving that request unanswered. */
void fsh_end_on_channel(void);
void fsh_end_on_request(void);
/* fs-manager is registered again at a new endpoint, with the same files and
 * no descriptors; wasmos_fs_endpoint names the new one. */
void fsh_restart(void);
/* The next request the stub receives completes with `status`. */
void fsh_fail_next(int32_t status);
/* Queue an answer: the next request the stub receives with no answer queued
 * before this one completes with status 0, the reply words r0..r3 and
 * `length` result bytes from `result` (as many as its result_max takes),
 * whatever its opcode, so a request the stub does not serve itself (SEEK,
 * READDIR, READLINK, ...) gets the answer a test scripts. At most
 * FSH_ANSWERS wait; one more is dropped. */
#define FSH_ANSWERS 4
void fsh_answer_next(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, const void* result,
                     uint32_t length);

/* Plain-IPC sends to the stub's endpoint taken by fsh_plain_accept. */
extern int g_fsh_plain_accepted;
/* From now until fsh_reset, a plain-IPC send to the stub's endpoint (any of
 * its endpoints across fsh_restart) succeeds and is counted in
 * g_fsh_plain_accepted instead of being refused WASMOS_FULL; the stub never
 * answers it, so only fs-manager's end (its hangup) completes the sender's
 * wait. */
void fsh_plain_accept(void);
/* An OPEN of file `name` (created empty if missing) completes with `status`
 * until fsh_reset; fsh_restart keeps it with the files. */
void fsh_file_fail_open(const char* name, int32_t status);

#endif /* WASMOS_TEST_FS_CHAN_HOST_H */
