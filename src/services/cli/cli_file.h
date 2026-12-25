/* cli_file.h - the shell's filesystem jobs and its PATH lookup.
 *
 * The shell reads files -- a command's PATH candidates, a script -- through
 * the libsys FS futures on its own loop (wasmos_sys_wasm_fs_*_async,
 * docs/architecture/32-coroutines-futures-promises.md, section 51), never
 * through a libc file call, so the loop keeps serving the vt, the process
 * manager and its children while fs-manager answers
 * (docs/architecture/23-cli-and-user-space.md, "Scripts").
 *
 * A job is one open file: cli_file_open, any number of cli_file_read, one
 * cli_file_close. Each starts one request and returns; the request's outcome
 * is reported through the job's ops, and only from cli_file_step, which the
 * shell runs from its main loop -- never from the call that started it. */
#ifndef WASMOS_CLI_FILE_H
#define WASMOS_CLI_FILE_H

#include <stdint.h>

#include "wasmos/libsys.h"

/* Bytes asked for by one READ, and the size of a job's chunk buffer. */
#define CLI_FILE_CHUNK 1024

typedef struct cli_file_job cli_file_job_t;

/* A request that finds fs-manager's queue full (WASMOS_FULL) is sent again
 * from cli_file_step, a yield apart, up to WASMOS_SYS_FS_SEND_RETRY_LIMIT
 * sends; a queue still full after the last one is reported as
 * WASMOS_ERR_FS_BACKEND_IPC. What a job reports, each from cli_file_step:
 * - opened: `status` is 0 with the file open, or the packed reason the open
 *   failed, after which the job is idle and reports nothing more.
 * - read: `len` bytes (> 0) are in job->chunk, 0 is the end of the file, or a
 *   negative packed reason the read failed; the file stays open either way.
 * - closed: the job is idle again. What fs-manager answered to the close
 *   changes nothing: a descriptor it never closed is reclaimed with the
 *   shell's client. */
typedef struct {
    void (*opened)(cli_file_job_t* job, int32_t status);
    void (*read)(cli_file_job_t* job, int32_t len);
    void (*closed)(cli_file_job_t* job);
} cli_file_ops_t;

typedef enum {
    CLI_FILE_IDLE = 0,
    CLI_FILE_OPENING, /* the open is in flight */
    CLI_FILE_OPEN,    /* open, no request in flight */
    CLI_FILE_READING, /* a read is in flight */
    CLI_FILE_CLOSING, /* the close is in flight, and a read the close overtook */
} cli_file_stage_t;

/* One job, owned by the caller and valid while it is not idle. `op` carries the
 * open and the reads, `close_op` the close, so a close is sent without waiting
 * for a read that may wait for input (a stream such as /dev/tty). */
struct cli_file_job {
    wasmos_sys_wasm_fs_operation_t op;
    wasmos_sys_wasm_fs_operation_t close_op;
    wasmos_future_t* future;       /* op's request, NULL when none is in flight */
    wasmos_future_t* close_future; /* close_op's request, NULL when none is in flight */
    const cli_file_ops_t* ops;
    void* user;
    int32_t fs_endpoint; /* the fs-manager this job's requests go to */
    int32_t fd;
    /* Sends of op's / close_op's current request that found fs-manager's queue
     * full; each is sent again from cli_file_step, up to
     * WASMOS_SYS_FS_SEND_RETRY_LIMIT sends, then reported as
     * WASMOS_ERR_FS_BACKEND_IPC. */
    int32_t full_sends;
    int32_t close_full_sends;
    uint8_t stage;     /* cli_file_stage_t */
    uint8_t close_due; /* closed while the open was in flight: close once it settles */
    char chunk[CLI_FILE_CHUNK];
};

/* The loop the jobs' futures run on and the endpoint their requests are sent
 * from: the shell's own. */
void cli_file_bind(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint);

/* fs-manager's endpoint for a new job or shell command, resolved afresh each
 * time: a restarted fs-manager registers a new endpoint, and one kept from an
 * earlier resolution names a process that has ended. The shell's reply
 * endpoint is made to await the endpoint returned (ipc_peer_await, one record
 * per awaited endpoint; docs/architecture/09-process-and-ipc.md,
 * "Peer Hangup"): the shell's own cd/ls/readlink requests are raw intents,
 * which the IPC-future bridge does not await, and the await's refusal tells an
 * ended fs-manager from a live one before anything is sent. A job's futures
 * are awaited by the bridge as well, and its hangup rejects them (doc 32 §51).
 * Returns the endpoint, WASMOS_ERR_FS_NOT_READY when no fs-manager is
 * registered, or WASMOS_PEER_GONE when the registered one has ended. */
int32_t cli_file_fs_endpoint(void);

/* fs-manager's answer to a request sent with cli_file_fs_send. */
typedef void (*cli_file_reply_fn)(void* user, const wasmos_ipc_message_t* reply);

/* Send one of the shell's own filesystem commands (cd, ls, readlink) to
 * fs-manager at `endpoint`, from the bound reply endpoint, as an intent of the
 * bound loop: `on_reply` runs once with fs-manager's answer. If fs-manager ends
 * first (its hangup, owed because cli_file_fs_endpoint awaited it), `on_reply`
 * runs once instead with an FS_IPC_ERROR carrying WASMOS_PEER_GONE, so the
 * command completes either way. A full queue is retried, a yield apart,
 * CLI_REQ_SEND_RETRIES times. The shell has one such command in flight at a
 * time. Returns 0, or the send's status. */
int32_t cli_file_fs_send(int32_t endpoint, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                         int32_t arg3, cli_file_reply_fn on_reply);

/* Open `path` read-only on an idle `job`. Returns 0 once the open is in flight
 * -- ops->opened then runs exactly once, from cli_file_step -- or, with nothing
 * in flight and no op run: WASMOS_AGAIN for a job that is not idle,
 * WASMOS_ERR_FS_NOT_READY when no fs-manager is registered,
 * WASMOS_PEER_GONE when the registered one has ended, or WASMOS_ERR_FS_BUFFER
 * when the path's transfer buffer cannot be set up. */
int32_t cli_file_open(cli_file_job_t* job, const char* path, const cli_file_ops_t* ops, void* user);

/* Ask for the next chunk of an open job. Returns 0 once the read is in flight
 * (ops->read follows), WASMOS_AGAIN for a job that is not open with nothing in
 * flight, or WASMOS_ERR_FS_BUFFER when the read cannot be started. */
int32_t cli_file_read(cli_file_job_t* job);

/* Close the job: its file, a read in flight (whose answer is then discarded),
 * or an open in flight (closed once it settles). ops->closed follows from
 * cli_file_step; an idle job, or one already closing, is left alone. */
void cli_file_close(cli_file_job_t* job);

/* Report what settled since the last call. Returns 1 when the job moved, so
 * the shell steps again before it parks; 0 while it waits or is idle. */
int cli_file_step(cli_file_job_t* job);

/* A PATH lookup: a bare command name looked for in each $PATH directory in
 * order, then in the working directory, by opening each candidate. The first
 * candidate that opens is the answer. open() is the probe, not stat(): the
 * spawn reads the file, so a candidate that cannot be opened cannot be run.
 * Only a probe that finds the candidate absent (WASMOS_ERR_FS_NOT_FOUND,
 * _NOT_DIR, _IS_DIR) moves on to the next; any other failure ends the
 * lookup, so a directory that cannot be searched never lets a later
 * directory's same-named program run in its place. */
typedef void (*cli_lookup_done_fn)(void* user, int32_t status, const char* path);

typedef struct {
    cli_file_job_t job;
    char prog[96];      /* the file name looked for */
    char candidate[96]; /* the path being probed */
    char* path_env;     /* malloc'd copy of $PATH, NULL for none */
    char* cwd;          /* malloc'd copy of the working directory */
    cli_lookup_done_fn done;
    void* user;
    int32_t path_pos; /* offset in path_env of the next directory, -1 past the last */
    uint8_t active;
    uint8_t due;       /* the first probe is started by the next cli_lookup_step */
    uint8_t tried_cwd; /* the working-directory candidate was probed */
} cli_lookup_t;

/* Start looking up `prog` over `path_env` (may be NULL) and `cwd`. Returns 0
 * once the lookup is under way -- `done` then runs exactly once, from
 * cli_lookup_step, with 0 and the path that opened, or the reason none did:
 * the first probe failure other than absence, which ends the lookup, else
 * WASMOS_ERR_FS_NOT_FOUND -- or WASMOS_AGAIN while a lookup is active,
 * WASMOS_NOMEM when the copies cannot be made. */
int32_t cli_lookup_begin(cli_lookup_t* lookup, const char* prog, const char* path_env,
                         const char* cwd, cli_lookup_done_fn done, void* user);

/* Run the lookup's first probe when due and report what its job settled.
 * Returns 1 when anything moved. */
int cli_lookup_step(cli_lookup_t* lookup);

#endif
