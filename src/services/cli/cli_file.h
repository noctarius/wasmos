/* cli_file.h - the shell's filesystem jobs and its PATH lookup.
 *
 * The shell reads files -- a command's PATH candidates, a script -- through
 * the libsys fs layer on its own loop (wasmos_sys_wasm_fs_*_async: requests on
 * that loop's fs channel, wasmos/libsys.h), never through a libc file call, so
 * the loop keeps serving the vt, the process manager and its children while
 * fs-manager answers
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

/* What a job reports, each from cli_file_step:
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
    wasmos_sys_wasm_fs_request_t op;
    wasmos_sys_wasm_fs_request_t close_op;
    wasmos_future_t* future;       /* op's request, NULL when none is in flight */
    wasmos_future_t* close_future; /* close_op's request, NULL when none is in flight */
    const cli_file_ops_t* ops;
    void* user;
    int32_t fs_endpoint; /* the fs-manager this job's requests go to */
    int32_t fd;
    uint8_t stage;     /* cli_file_stage_t */
    uint8_t close_due; /* closed while the open was in flight: close once it settles */
    char chunk[CLI_FILE_CHUNK];
};

/* The loop the jobs' and the shell's own commands' requests run on (its fs
 * channel carries them), and the endpoint that awaits fs-manager: the
 * shell's own. */
void cli_file_bind(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint);

/* fs-manager's endpoint for a new job or shell command, resolved afresh each
 * time: a restarted fs-manager registers a new endpoint, and one kept from an
 * earlier resolution names a process that has ended. The shell's reply
 * endpoint is made to await the endpoint returned (ipc_peer_await, one record
 * per awaited endpoint; docs/architecture/09-process-and-ipc.md,
 * "Peer Hangup"), whose refusal tells an ended fs-manager from a live one
 * before anything is sent. A job's and a shell command's requests ride the
 * loop's fs channel, whose open awaits fs-manager, and its hangup fails them
 * with WASMOS_PEER_GONE (docs/architecture/33-completion-ports.md,
 * "Failure").
 * Returns the endpoint, WASMOS_ERR_FS_NOT_READY when no fs-manager is
 * registered, or WASMOS_PEER_GONE when the registered one has ended. */
int32_t cli_file_fs_endpoint(void);

/* Send one of the shell's own filesystem commands (cd, ls, readlink) to the
 * current fs-manager (cli_file_fs_endpoint) as a request of the libsys fs
 * layer's callback form on the bound loop's fs channel
 * (wasmos_sys_wasm_fs_path_send_cb when `path` is given, its flags 0, else
 * wasmos_sys_wasm_fs_request_send_cb with `payload`): `done` runs once, from a
 * later poll of the loop, with fs-manager's answer, or with WASMOS_PEER_GONE
 * when fs-manager ends first, so the command completes either way. A request
 * waits on the channel for its turn; nothing is refused for a full queue.
 * Returns 0, cli_file_fs_endpoint's code, or the layer's refusal (no callback
 * runs then). */
int32_t cli_file_fs_command(wasmos_sys_wasm_fs_request_t* request, uint32_t opcode,
                            const char* path, const void* payload, uint32_t length, void* dst,
                            uint32_t result_max, wasmos_sys_wasm_fs_done_fn done, void* user);

/* Open `path` read-only on an idle `job`. Returns 0 once the open is in flight
 * -- ops->opened then runs exactly once, from cli_file_step -- or, with nothing
 * in flight and no op run: WASMOS_AGAIN for a job that is not idle,
 * WASMOS_ERR_FS_NOT_READY when no fs-manager is registered,
 * WASMOS_PEER_GONE when the registered one has ended, or WASMOS_ERR_FS_BUFFER
 * when the open cannot be started. A path the request cannot carry is the
 * open's failure, reported through ops->opened. */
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
