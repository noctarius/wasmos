/* cli_file.c - the shell's filesystem jobs and its PATH lookup (cli_file.h). */
#include "cli_file.h"
#include "cli_types.h"

#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"

static wasmos_sys_event_loop_t* g_loop;
static int32_t g_reply_endpoint = -1;

void cli_file_bind(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint) {
    g_loop = loop;
    g_reply_endpoint = reply_endpoint;
}

int32_t cli_file_fs_endpoint(void) {
    const int32_t endpoint = wasmos_fs_endpoint();
    if (endpoint < 0) {
        return WASMOS_ERR_FS_NOT_READY;
    }
    if (wasmos_ipc_peer_await(g_reply_endpoint, endpoint) == WASMOS_NOENT) {
        return WASMOS_PEER_GONE;
    }
    return endpoint;
}

/* The shell's one command in flight through cli_file_fs_send: where it went
 * and who takes its answer, for the reject callback. */
static int32_t g_fs_command_endpoint = -1;
static cli_file_reply_fn g_fs_command_reply;

/* The loop's reject callback of that command: fs-manager ended before it
 * answered (WASMOS_IPC_HANGUP). The command completes with an FS_IPC_ERROR
 * carrying `status` (WASMOS_PEER_GONE), as if fs-manager had refused it. */
static void cli_file_fs_command_gone(void* user, int32_t status) {
    wasmos_ipc_message_t reply;
    memset(&reply, 0, sizeof(reply));
    reply.type = FS_IPC_ERROR;
    reply.arg0 = (uint32_t)status;
    reply.source = (uint32_t)g_fs_command_endpoint;
    reply.destination = (uint32_t)g_reply_endpoint;
    if (g_fs_command_reply) {
        g_fs_command_reply(user, &reply);
    }
}

int32_t cli_file_fs_send(int32_t endpoint, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                         int32_t arg3, cli_file_reply_fn on_reply) {
    int32_t rc;
    int32_t request_id = 0;
    for (int32_t tries = 0;;) {
        rc = wasmos_sys_intent_send(g_loop,
                                    endpoint,
                                    g_reply_endpoint,
                                    type,
                                    arg0,
                                    arg1,
                                    arg2,
                                    arg3,
                                    on_reply,
                                    0,
                                    &request_id);
        if (rc != WASMOS_FULL || ++tries >= CLI_REQ_SEND_RETRIES) {
            break;
        }
        (void)wasmos_sched_yield();
    }
    if (rc != 0) {
        return rc;
    }
    g_fs_command_endpoint = endpoint;
    g_fs_command_reply = on_reply;
    (void)wasmos_sys_intent_on_reject(g_loop, request_id, cli_file_fs_command_gone);
    return 0;
}

int32_t cli_file_open(cli_file_job_t* job, const char* path, const cli_file_ops_t* ops,
                      void* user) {
    int32_t endpoint;
    if (!job || job->stage != CLI_FILE_IDLE) {
        return WASMOS_AGAIN;
    }
    endpoint = cli_file_fs_endpoint();
    if (endpoint < 0) {
        return endpoint;
    }
    job->future = wasmos_sys_wasm_fs_open_async(
        g_loop, &job->op, endpoint, g_reply_endpoint, path, O_RDONLY, 0);
    if (!job->future) {
        return WASMOS_ERR_FS_BUFFER;
    }
    job->close_future = 0;
    job->full_sends = 0;
    job->close_full_sends = 0;
    job->ops = ops;
    job->user = user;
    job->fs_endpoint = endpoint;
    job->fd = -1;
    job->close_due = 0;
    job->stage = CLI_FILE_OPENING;
    return 0;
}

int32_t cli_file_read(cli_file_job_t* job) {
    if (!job || job->stage != CLI_FILE_OPEN) {
        return WASMOS_AGAIN;
    }
    job->future = wasmos_sys_wasm_fs_read_async(g_loop,
                                                &job->op,
                                                job->fs_endpoint,
                                                g_reply_endpoint,
                                                job->fd,
                                                job->chunk,
                                                CLI_FILE_CHUNK,
                                                0);
    if (!job->future) {
        return WASMOS_ERR_FS_BUFFER;
    }
    job->full_sends = 0;
    job->stage = CLI_FILE_READING;
    return 0;
}

/* Send the close of an open descriptor. A close that cannot be sent leaves
 * close_future NULL, which cli_file_step reports as closed. */
static void cli_file_send_close(cli_file_job_t* job) {
    job->close_future = wasmos_sys_wasm_fs_close_async(
        g_loop, &job->close_op, job->fs_endpoint, g_reply_endpoint, job->fd, 0);
    job->close_full_sends = 0;
    job->stage = CLI_FILE_CLOSING;
}

void cli_file_close(cli_file_job_t* job) {
    if (!job) {
        return;
    }
    switch (job->stage) {
    case CLI_FILE_OPENING:
        job->close_due = 1;
        break;
    case CLI_FILE_OPEN:
    case CLI_FILE_READING:
        cli_file_send_close(job);
        break;
    default:
        break;
    }
}

static int cli_file_settled(wasmos_future_t* future) {
    int32_t status = 0;
    uintptr_t value = 0;
    return future && wasmos_future_poll(future, &status, &value);
}

/* A settled request that fs-manager's full queue refused (WASMOS_FULL) is sent
 * again, the same message on the same record with its transfer buffer still
 * lent, after a yield that gives fs-manager a turn: from cli_file_step, never
 * from a loop callback, up to WASMOS_SYS_FS_SEND_RETRY_LIMIT sends in all
 * (libc's rule, src/libc/src/unistd.c). Returns 1 when it was sent again,
 * with *future the new request; 0 for any other outcome, or once the sends are
 * spent, which the caller reports as WASMOS_ERR_FS_BACKEND_IPC. */
static int cli_file_resend_full(wasmos_sys_wasm_fs_operation_t* op, wasmos_future_t** future,
                                int32_t* full_sends) {
    int32_t status = 0;
    uintptr_t value = 0;
    wasmos_sys_wasm_fs_request_t* request = &op->request;
    int32_t endpoint, reply_endpoint, type, args[4];
    if (!wasmos_future_poll(*future, &status, &value) || status != WASMOS_FULL ||
        *full_sends + 1 >= WASMOS_SYS_FS_SEND_RETRY_LIMIT) {
        return 0;
    }
    (*full_sends)++;
    endpoint = request->fs_endpoint;
    reply_endpoint = request->reply_endpoint;
    type = request->msg_type;
    memcpy(args, request->args, sizeof(args));
    (void)wasmos_sched_yield();
    wasmos_sys_wasm_fs_request_init(request);
    *future = wasmos_sys_wasm_fs_request_send(
        g_loop, request, endpoint, reply_endpoint, type, args[0], args[1], args[2], args[3], 0);
    if (!*future) {
        /* The record refused the send outright: settled as a failed send. */
        (void)wasmos_promise_reject(&request->ipc.promise, WASMOS_ERR_FS_BACKEND_IPC);
        *future = &request->ipc.future;
    }
    return 1;
}

/* What a finished request reports: a queue still full after the last send is
 * WASMOS_ERR_FS_BACKEND_IPC, the code libc gives it. */
static int32_t cli_file_result(int32_t result) {
    return result == WASMOS_FULL ? WASMOS_ERR_FS_BACKEND_IPC : result;
}

static void cli_file_idle(cli_file_job_t* job) {
    job->stage = CLI_FILE_IDLE;
    job->future = 0;
    job->close_future = 0;
    job->fd = -1;
}

int cli_file_step(cli_file_job_t* job) {
    int32_t result;

    if (!job) {
        return 0;
    }
    switch (job->stage) {
    case CLI_FILE_OPENING:
        if (!cli_file_settled(job->future)) {
            return 0;
        }
        if (cli_file_resend_full(&job->op, &job->future, &job->full_sends)) {
            return 1;
        }
        job->future = 0;
        result = cli_file_result(wasmos_sys_wasm_fs_operation_finish(&job->op, 0, 0, 0));
        if (result < 0) {
            cli_file_idle(job);
            if (job->close_due) {
                job->ops->closed(job);
            } else {
                job->ops->opened(job, result);
            }
            return 1;
        }
        job->fd = result;
        job->stage = CLI_FILE_OPEN;
        if (job->close_due) {
            cli_file_send_close(job);
            return 1;
        }
        job->ops->opened(job, 0);
        return 1;
    case CLI_FILE_READING:
        if (!cli_file_settled(job->future)) {
            return 0;
        }
        if (cli_file_resend_full(&job->op, &job->future, &job->full_sends)) {
            return 1;
        }
        job->future = 0;
        result = cli_file_result(
            wasmos_sys_wasm_fs_operation_finish(&job->op, job->chunk, CLI_FILE_CHUNK, 0));
        if (result > CLI_FILE_CHUNK) {
            result = WASMOS_ERR_FS_BACKEND_IPC;
        }
        job->stage = CLI_FILE_OPEN;
        job->ops->read(job, result);
        return 1;
    case CLI_FILE_CLOSING:
        if (job->future && cli_file_settled(job->future)) {
            /* The read the close overtook: its answer is not wanted. */
            job->future = 0;
            (void)wasmos_sys_wasm_fs_operation_finish(&job->op, 0, 0, 0);
            return 1;
        }
        if (job->future || (job->close_future && !cli_file_settled(job->close_future))) {
            return 0;
        }
        if (job->close_future &&
            cli_file_resend_full(&job->close_op, &job->close_future, &job->close_full_sends)) {
            return 1;
        }
        if (job->close_future) {
            (void)wasmos_sys_wasm_fs_operation_finish(&job->close_op, 0, 0, 0);
        }
        cli_file_idle(job);
        job->ops->closed(job);
        return 1;
    default:
        return 0;
    }
}

/* --- PATH lookup --- */

static void cli_lookup_next(cli_lookup_t* lookup);

static char* cli_lookup_copy(const char* text) {
    const size_t len = strlen(text);
    char* copy = malloc(len + 1u);
    if (copy) {
        memcpy(copy, text, len + 1u);
    }
    return copy;
}

/* The lookup ended: `done` runs with `status` and, on 0, the candidate. */
static void cli_lookup_end(cli_lookup_t* lookup, int32_t status) {
    const cli_lookup_done_fn done = lookup->done;
    free(lookup->path_env);
    free(lookup->cwd);
    lookup->path_env = 0;
    lookup->cwd = 0;
    lookup->active = 0;
    done(lookup->user, status, status == 0 ? lookup->candidate : 0);
}

/* A probe failure that says the candidate is not a runnable file there: the
 * name is absent, a component of the directory is not a directory, or the
 * name is a directory. The lookup goes on to the next candidate only after
 * one of these; any other failure is reported, since a later directory's
 * same-named file is not the program the failed one may hold. */
static int cli_lookup_absent(int32_t status) {
    return status == WASMOS_ERR_FS_NOT_FOUND || status == WASMOS_ERR_FS_NOT_DIR ||
           status == WASMOS_ERR_FS_IS_DIR;
}

static void cli_lookup_opened(cli_file_job_t* job, int32_t status) {
    cli_lookup_t* lookup = job->user;
    if (status == 0) {
        /* It opens, so the spawn can read it: closed before it is reported. */
        cli_file_close(job);
        return;
    }
    if (!cli_lookup_absent(status)) {
        cli_lookup_end(lookup, status);
        return;
    }
    cli_lookup_next(lookup);
}

static void cli_lookup_read(cli_file_job_t* job, int32_t len) {
    (void)job;
    (void)len;
}

static void cli_lookup_closed(cli_file_job_t* job) {
    cli_lookup_end(job->user, 0);
}

static const cli_file_ops_t k_lookup_ops = {
    .opened = cli_lookup_opened,
    .read = cli_lookup_read,
    .closed = cli_lookup_closed,
};

/* The next candidate into lookup->candidate: the next $PATH directory's, then
 * the working directory's. Returns 0, or WASMOS_ERR_FS_NOT_FOUND when none is
 * left. A directory too long for a candidate is skipped; a working-directory
 * candidate that does not fit ends the lookup. */
static int32_t cli_lookup_candidate(cli_lookup_t* lookup) {
    const char* path = lookup->path_env;
    char* candidate = lookup->candidate;
    const int32_t cap = (int32_t)sizeof(lookup->candidate);
    int n;

    while (path && lookup->path_pos >= 0) {
        const int32_t seg_start = lookup->path_pos;
        int32_t i = seg_start;
        while (path[i] != ':' && path[i] != '\0') {
            i++;
        }
        lookup->path_pos = path[i] == '\0' ? -1 : i + 1;
        const int32_t seg_len = i - seg_start;
        if (seg_len > 0 && seg_len < cap) {
            int32_t pos = 0;
            for (int32_t j = 0; j < seg_len && pos + 1 < cap; ++j) {
                candidate[pos++] = path[seg_start + j];
            }
            if (pos > 0 && candidate[pos - 1] != '/' && pos + 1 < cap) {
                candidate[pos++] = '/';
            }
            for (int32_t j = 0; lookup->prog[j] && pos + 1 < cap; ++j) {
                candidate[pos++] = lookup->prog[j];
            }
            candidate[pos] = '\0';
            return 0;
        }
    }
    if (lookup->tried_cwd) {
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    lookup->tried_cwd = 1;
    if (lookup->cwd[0] == '/' && lookup->cwd[1] == '\0') {
        n = snprintf(candidate, (size_t)cap, "/%s", lookup->prog);
    } else {
        n = snprintf(candidate, (size_t)cap, "%s/%s", lookup->cwd, lookup->prog);
    }
    return n < 0 || n >= cap ? WASMOS_ERR_FS_NOT_FOUND : 0;
}

/* Probe the next candidate, or end the lookup with WASMOS_ERR_FS_NOT_FOUND
 * when none is left. A probe that cannot be started ends the lookup with its
 * reason. */
static void cli_lookup_next(cli_lookup_t* lookup) {
    int32_t rc;
    if (cli_lookup_candidate(lookup) != 0) {
        cli_lookup_end(lookup, WASMOS_ERR_FS_NOT_FOUND);
        return;
    }
    rc = cli_file_open(&lookup->job, lookup->candidate, &k_lookup_ops, lookup);
    if (rc != 0) {
        cli_lookup_end(lookup, rc);
    }
}

int32_t cli_lookup_begin(cli_lookup_t* lookup, const char* prog, const char* path_env,
                         const char* cwd, cli_lookup_done_fn done, void* user) {
    if (!lookup || !prog || !cwd || !done) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (lookup->active || lookup->job.stage != CLI_FILE_IDLE) {
        return WASMOS_AGAIN;
    }
    lookup->path_env = path_env ? cli_lookup_copy(path_env) : 0;
    lookup->cwd = cli_lookup_copy(cwd);
    if ((path_env && !lookup->path_env) || !lookup->cwd) {
        free(lookup->path_env);
        free(lookup->cwd);
        lookup->path_env = 0;
        lookup->cwd = 0;
        return WASMOS_NOMEM;
    }
    (void)snprintf(lookup->prog, sizeof(lookup->prog), "%s", prog);
    lookup->candidate[0] = '\0';
    lookup->done = done;
    lookup->user = user;
    lookup->path_pos = 0;
    lookup->tried_cwd = 0;
    lookup->active = 1;
    lookup->due = 1;
    return 0;
}

int cli_lookup_step(cli_lookup_t* lookup) {
    int moved = 0;
    if (!lookup) {
        return 0;
    }
    if (lookup->due) {
        lookup->due = 0;
        cli_lookup_next(lookup);
        moved = 1;
    }
    return cli_file_step(&lookup->job) || moved;
}
