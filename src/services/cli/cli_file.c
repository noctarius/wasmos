/* cli_file.c - the shell's filesystem jobs and its PATH lookup (cli_file.h). */
#include "cli_file.h"

#include <stdint.h>

#include "fcntl.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"

static wasmos_sys_event_loop_t* g_loop;
static int32_t g_reply_endpoint = -1;
/* fs-manager's endpoint, resolved by the first open. */
static int32_t g_fs_endpoint = -1;

void cli_file_bind(wasmos_sys_event_loop_t* loop, int32_t reply_endpoint) {
    g_loop = loop;
    g_reply_endpoint = reply_endpoint;
}

/* fs-manager's endpoint for a new job, or WASMOS_ERR_FS_NOT_READY. */
static int32_t cli_file_fs_endpoint(void) {
    if (g_fs_endpoint < 0) {
        g_fs_endpoint = wasmos_fs_endpoint();
    }
    return g_fs_endpoint < 0 ? WASMOS_ERR_FS_NOT_READY : g_fs_endpoint;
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
    job->stage = CLI_FILE_READING;
    return 0;
}

/* Send the close of an open descriptor. A close that cannot be sent leaves
 * close_future NULL, which cli_file_step reports as closed. */
static void cli_file_send_close(cli_file_job_t* job) {
    job->close_future = wasmos_sys_wasm_fs_close_async(
        g_loop, &job->close_op, job->fs_endpoint, g_reply_endpoint, job->fd, 0);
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
        job->future = 0;
        result = wasmos_sys_wasm_fs_operation_finish(&job->op, 0, 0, 0);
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
        job->future = 0;
        result = wasmos_sys_wasm_fs_operation_finish(&job->op, job->chunk, CLI_FILE_CHUNK, 0);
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

void cli_file_peer_gone(cli_file_job_t* job, int32_t endpoint) {
    if (!job || job->stage == CLI_FILE_IDLE || job->fs_endpoint != endpoint) {
        return;
    }
    if (job->future) {
        wasmos_sys_wasm_ipc_future_cancel(&job->op.request.ipc, WASMOS_PEER_GONE);
    }
    if (job->close_future) {
        wasmos_sys_wasm_ipc_future_cancel(&job->close_op.request.ipc, WASMOS_PEER_GONE);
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

static void cli_lookup_opened(cli_file_job_t* job, int32_t status) {
    cli_lookup_t* lookup = job->user;
    if (status == 0) {
        /* It opens, so the spawn can read it: closed before it is reported. */
        cli_file_close(job);
        return;
    }
    if (lookup->reason == 0 && status != WASMOS_ERR_FS_NOT_FOUND) {
        lookup->reason = status;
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

/* Probe the next candidate, or end the lookup when none is left. A probe that
 * cannot be started counts as that candidate's failure. */
static void cli_lookup_next(cli_lookup_t* lookup) {
    for (;;) {
        int32_t rc;
        if (cli_lookup_candidate(lookup) != 0) {
            cli_lookup_end(lookup, lookup->reason != 0 ? lookup->reason : WASMOS_ERR_FS_NOT_FOUND);
            return;
        }
        rc = cli_file_open(&lookup->job, lookup->candidate, &k_lookup_ops, lookup);
        if (rc == 0) {
            return;
        }
        if (lookup->reason == 0 && rc != WASMOS_ERR_FS_NOT_FOUND) {
            lookup->reason = rc;
        }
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
    lookup->reason = 0;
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
