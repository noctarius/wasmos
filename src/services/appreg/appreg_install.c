/* appreg_install.c - see appreg_install.h. */
#include "appreg_install.h"

#include <stdlib.h>
#include <string.h>

#include "fcntl.h"
#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

/* The job's transfer buffer: one READ/WRITE chunk, and every path a request
 * names (RENAME names two, NUL-separated). */
#define JOB_CHUNK 16384
/* Times a request answered WASMOS_ERR_FS_CLIENT_INFLIGHT (the one retryable fs
 * code: this process already has 16 plain-IPC requests in flight,
 * docs/architecture/33-completion-ports.md, "Plain IPC") is sent again, each
 * after JOB_INFLIGHT_PAUSE_TICKS scheduler ticks, before the job fails.
 * WASMOS_ERR_FS_BUSY is final. */
#define JOB_FS_INFLIGHT_RETRIES 8
#define JOB_INFLIGHT_PAUSE_TICKS 10
#define PART_SUFFIX ".part"

typedef enum {
    JOB_IDLE = 0,
    JOB_MKDIR,      /* the install directory */
    JOB_OPEN_SRC,   /* the source package */
    JOB_OPEN_PART,  /* <target>.part, created and truncated */
    JOB_READ,       /* a chunk of the source */
    JOB_WRITE,      /* the rest of that chunk to <target>.part */
    JOB_CLOSE_SRC,  /* the source, once read to its end */
    JOB_CLOSE_PART, /* <target>.part, once written */
    JOB_VERIFY,     /* PROC_IPC_APP_VERIFY of <target>.part */
    JOB_RENAME,     /* <target>.part over <target> */
    JOB_UNLINK,     /* the package being removed */
    /* Undoing a failed install; each step's answer is not looked at. */
    JOB_UNDO_SRC,
    JOB_UNDO_PART,
    JOB_UNDO_UNLINK,
} job_step_t;

struct appreg_job {
    wasmos_sys_event_loop_t* loop;
    int32_t reply_endpoint;
    int32_t fs_endpoint;
    int32_t proc_endpoint;
    appreg_job_done_fn done;
    void* user;

    job_step_t step;
    int32_t request_id;       /* the intent in flight, 0 for none */
    int32_t sent_at;          /* scheduler tick it was sent at */
    int32_t inflight_retries; /* FS_CLIENT_INFLIGHT answers to the current request */
    int32_t retry_at;         /* tick to send it again at, 0 when not waiting */

    int32_t buffer; /* the transfer buffer, -1 when none */
    int32_t grant;  /* fs-manager's READ|WRITE borrow of it */
    wasmos_app_verify_t verify;

    char* dir;    /* the install directory */
    char* source; /* install: the source package */
    char* target; /* <dir>/<file name> */
    char* part;   /* install: <target>.part */
    int32_t src_fd, part_fd;
    int32_t closing_fd; /* the descriptor of the CLOSE in flight */
    int part_made;      /* <target>.part may exist: undo unlinks it */
    int32_t status;     /* what a failed install ends with once undone */
    uint32_t trust;     /* the copy's APP_TRUST_* once verified */

    uint8_t chunk[JOB_CHUNK]; /* the chunk being copied */
    int32_t chunk_len, chunk_done;
};

static void on_reply(void* user, const wasmos_ipc_message_t* msg);
static void undo(appreg_job_t* j);

appreg_job_t* appreg_job_create(void) {
    appreg_job_t* j = (appreg_job_t*)calloc(1, sizeof(*j));
    if (j) {
        j->buffer = -1;
        j->verify.bid = -1;
        j->src_fd = j->part_fd = j->closing_fd = -1;
    }
    return j;
}

int appreg_job_busy(const appreg_job_t* job) {
    return job && job->step != JOB_IDLE;
}

static char* dup_cat(const char* a, const char* b, const char* c) {
    const size_t la = strlen(a), lb = strlen(b), lc = strlen(c);
    char* out = (char*)malloc(la + lb + lc + 1);
    if (out) {
        memcpy(out, a, la);
        memcpy(out + la, b, lb);
        memcpy(out + la + lb, c, lc);
        out[la + lb + lc] = '\0';
    }
    return out;
}

static int ends_with_wap(const char* name) {
    const size_t len = strlen(name);
    return len > 4 && strcmp(name + len - 4, ".wap") == 0;
}

/* Release everything the job holds and make it idle. */
static void reset(appreg_job_t* j) {
    if (j->buffer >= 0)
        (void)wasmos_xfer_buffer_release(j->buffer); /* also ends fs-manager's grant */
    j->buffer = -1;
    j->grant = 0;
    wasmos_app_verify_release(&j->verify);
    free(j->dir);
    free(j->source);
    free(j->target);
    free(j->part);
    j->dir = j->source = j->target = j->part = NULL;
    j->src_fd = j->part_fd = j->closing_fd = -1;
    j->part_made = 0;
    j->request_id = 0;
    j->retry_at = 0;
    j->inflight_retries = 0;
    j->step = JOB_IDLE;
}

static void finish(appreg_job_t* j, int32_t status) {
    const uint32_t trust = status == WASMOS_ERR_NONE ? j->trust : 0u;
    appreg_job_done_fn done = j->done;
    void* user = j->user;
    reset(j);
    done(user, status, trust);
}

/* TODO(#1062): this request goes to fs-manager as plain IPC, which fs-manager
 * serves only up to its client cap and refuses with WASMOS_FULL when its
 * queue is full; it moves to the fs channel (the libsys fs layer) in PR 4. */
static int32_t send(appreg_job_t* j, job_step_t step, int32_t type, int32_t a0, int32_t a1,
                    int32_t a2, int32_t a3) {
    j->step = step;
    j->sent_at = wasmos_sched_ticks();
    j->retry_at = 0;
    if (wasmos_sys_intent_send(j->loop,
                               j->fs_endpoint,
                               j->reply_endpoint,
                               type,
                               a0,
                               a1,
                               a2,
                               a3,
                               on_reply,
                               j,
                               &j->request_id) != 0) {
        j->request_id = 0;
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_NONE;
}

/* Put `path` (unterminated; its length goes in arg0) in the buffer and send
 * `type` naming it, with `a1`. */
static int32_t send_path(appreg_job_t* j, job_step_t step, int32_t type, const char* path,
                         int32_t a1) {
    const int32_t len = (int32_t)strlen(path);
    if (len <= 0 || len >= JOB_CHUNK)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    if (wasmos_xfer_buffer_write(j->buffer, path, len, 0) != 0)
        return WASMOS_ERR_FS_BUFFER;
    return send(j, step, type, len, a1, j->buffer, j->grant);
}

/* RENAME <part> to <target>: the two paths at 0 and at strlen(part) + 1. */
static int32_t send_rename(appreg_job_t* j) {
    const int32_t from = (int32_t)strlen(j->part), to = (int32_t)strlen(j->target);
    if (from + to + 2 > JOB_CHUNK)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    if (wasmos_xfer_buffer_write(j->buffer, j->part, from + 1, 0) != 0 ||
        wasmos_xfer_buffer_write(j->buffer, j->target, to + 1, from + 1) != 0)
        return WASMOS_ERR_FS_BUFFER;
    return send(j, JOB_RENAME, FS_IPC_RENAME_REQ, from, to, j->buffer, j->grant);
}

/* CLOSE `fd`, which the caller no longer counts as open: kept in closing_fd
 * for a resend. */
static int32_t send_close(appreg_job_t* j, job_step_t step, int32_t fd) {
    j->closing_fd = fd;
    return send(j, step, FS_IPC_CLOSE_REQ, fd, 0, 0, 0);
}

static int32_t send_read(appreg_job_t* j) {
    return send(j, JOB_READ, FS_IPC_READ_REQ, j->src_fd, JOB_CHUNK, j->buffer, j->grant);
}

/* WRITE the part of the chunk not yet written; it goes at the buffer's start. */
static int32_t send_write(appreg_job_t* j) {
    const int32_t left = j->chunk_len - j->chunk_done;
    if (wasmos_xfer_buffer_write(j->buffer, j->chunk + j->chunk_done, left, 0) != 0)
        return WASMOS_ERR_FS_BUFFER;
    return send(j, JOB_WRITE, FS_IPC_WRITE_REQ, j->part_fd, left, j->buffer, j->grant);
}

static void on_verified(void* user, const wasmos_ipc_message_t* msg);

static int32_t send_verify(appreg_job_t* j) {
    int32_t a0, a1, a2;
    int32_t rc = wasmos_app_verify_prepare(&j->verify, j->proc_endpoint, j->part);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    wasmos_app_verify_args(&j->verify, &a0, &a1, &a2);
    j->step = JOB_VERIFY;
    j->sent_at = wasmos_sched_ticks();
    if (wasmos_sys_intent_send(j->loop,
                               j->proc_endpoint,
                               j->reply_endpoint,
                               PROC_IPC_APP_VERIFY,
                               a0,
                               a1,
                               a2,
                               0,
                               on_verified,
                               j,
                               &j->request_id) != 0) {
        j->request_id = 0;
        wasmos_app_verify_release(&j->verify);
        return WASMOS_PEER_GONE;
    }
    return WASMOS_ERR_NONE;
}

/* The current step's request, again (after FS_CLIENT_INFLIGHT). */
static int32_t resend(appreg_job_t* j) {
    switch (j->step) {
    case JOB_MKDIR:
        return send_path(j, JOB_MKDIR, FS_IPC_MKDIR_REQ, j->dir, 0);
    case JOB_OPEN_SRC:
        return send_path(j, JOB_OPEN_SRC, FS_IPC_OPEN_REQ, j->source, O_RDONLY);
    case JOB_OPEN_PART:
        return send_path(j, JOB_OPEN_PART, FS_IPC_OPEN_REQ, j->part, O_WRONLY | O_CREAT | O_TRUNC);
    case JOB_READ:
        return send_read(j);
    case JOB_WRITE:
        return send_write(j);
    case JOB_CLOSE_SRC:
    case JOB_UNDO_SRC:
    case JOB_CLOSE_PART:
    case JOB_UNDO_PART:
        return send_close(j, j->step, j->closing_fd);
    case JOB_RENAME:
        return send_rename(j);
    case JOB_UNLINK:
        return send_path(j, JOB_UNLINK, FS_IPC_UNLINK_REQ, j->target, 0);
    case JOB_UNDO_UNLINK:
        return send_path(j, JOB_UNDO_UNLINK, FS_IPC_UNLINK_REQ, j->part, 0);
    case JOB_VERIFY:
    case JOB_IDLE:
        break;
    }
    return WASMOS_INVAL;
}

/* A failed install ends with `status` once undone. */
static void fail(appreg_job_t* j, int32_t status) {
    j->status = status;
    undo(j);
}

/* The next undo step still owed, or the end of the job: close the source, then
 * <target>.part, then unlink <target>.part. A step that cannot be sent is
 * passed over. */
static void undo(appreg_job_t* j) {
    j->inflight_retries = 0;
    if (j->src_fd >= 0) {
        const int32_t fd = j->src_fd;
        j->src_fd = -1;
        if (send_close(j, JOB_UNDO_SRC, fd) == WASMOS_ERR_NONE)
            return;
    }
    if (j->part_fd >= 0) {
        const int32_t fd = j->part_fd;
        j->part_fd = -1;
        if (send_close(j, JOB_UNDO_PART, fd) == WASMOS_ERR_NONE)
            return;
    }
    if (j->part_made) {
        j->part_made = 0;
        if (send_path(j, JOB_UNDO_UNLINK, FS_IPC_UNLINK_REQ, j->part, 0) == WASMOS_ERR_NONE)
            return;
    }
    finish(j, j->status);
}

/* Go on to `rc`'s step, or fail with it. */
static void go(appreg_job_t* j, int32_t rc) {
    if (rc != WASMOS_ERR_NONE)
        fail(j, rc);
}

static void on_verified(void* user, const wasmos_ipc_message_t* msg) {
    appreg_job_t* j = (appreg_job_t*)user;
    wasmos_app_verify_desc_t d;
    j->request_id = 0;
    const int32_t rc = wasmos_app_verify_result(&j->verify, msg, &d);
    wasmos_app_verify_release(&j->verify);
    if (rc != WASMOS_ERR_NONE) {
        fail(j, rc);
        return;
    }
    /* A convenience, not the boundary: the kernel verifies again on every
     * start and refuses this package there; it is not installed only so that
     * nothing is listed that could never start. */
    if (d.trust == APP_TRUST_INVALID) {
        fail(j, WASMOS_ERR_APPREG_ALTERED);
        return;
    }
    j->trust = d.trust;
    go(j, send_rename(j));
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    appreg_job_t* j = (appreg_job_t*)user;
    const int ok = msg->type == FS_IPC_RESP && msg->arg0 >= 0;
    const int32_t code =
        ok ? WASMOS_ERR_NONE
           : (msg->type == FS_IPC_ERROR && msg->arg0 < 0 ? msg->arg0 : WASMOS_ERR_FS_IO);
    j->request_id = 0;
    if (code == WASMOS_ERR_FS_CLIENT_INFLIGHT) {
        if (++j->inflight_retries > JOB_FS_INFLIGHT_RETRIES) {
            if (j->step >= JOB_UNDO_SRC)
                undo(j);
            else if (j->step == JOB_UNLINK)
                finish(j, code);
            else
                fail(j, code);
            return;
        }
        /* Sent again by appreg_job_tick once the pause is over. */
        j->retry_at = wasmos_sched_ticks() + JOB_INFLIGHT_PAUSE_TICKS;
        if (j->retry_at == 0)
            j->retry_at = 1;
        return;
    }
    j->inflight_retries = 0;
    switch (j->step) {
    case JOB_MKDIR: {
        if (!ok && code != WASMOS_ERR_FS_EXISTS) {
            finish(j, code); /* nothing created yet: nothing to undo */
            return;
        }
        const int32_t rc = send_path(j, JOB_OPEN_SRC, FS_IPC_OPEN_REQ, j->source, O_RDONLY);
        if (rc != WASMOS_ERR_NONE)
            finish(j, rc); /* nothing opened yet: nothing to undo */
        return;
    }
    case JOB_OPEN_SRC:
        if (!ok) {
            finish(j, code);
            return;
        }
        j->src_fd = msg->arg0;
        j->part_made = 1; /* the open may create it even when its answer is lost */
        go(j, send_path(j, JOB_OPEN_PART, FS_IPC_OPEN_REQ, j->part, O_WRONLY | O_CREAT | O_TRUNC));
        return;
    case JOB_OPEN_PART:
        if (!ok) {
            fail(j, code);
            return;
        }
        j->part_fd = msg->arg0;
        go(j, send_read(j));
        return;
    case JOB_READ: {
        const int32_t got = ok ? msg->arg0 : -1;
        if (got < 0 || got > JOB_CHUNK ||
            (got > 0 && wasmos_xfer_buffer_read(j->buffer, j->chunk, got, 0) != 0)) {
            fail(j, ok ? WASMOS_ERR_FS_IO : code);
            return;
        }
        if (got == 0) { /* the source's end */
            const int32_t fd = j->src_fd;
            j->src_fd = -1;
            go(j, send_close(j, JOB_CLOSE_SRC, fd));
            return;
        }
        j->chunk_len = got;
        j->chunk_done = 0;
        go(j, send_write(j));
        return;
    }
    case JOB_WRITE: {
        const int32_t put = ok ? msg->arg0 : -1;
        if (put <= 0 || put > j->chunk_len - j->chunk_done) {
            fail(j, ok ? WASMOS_ERR_FS_IO : code);
            return;
        }
        j->chunk_done += put;
        go(j, j->chunk_done < j->chunk_len ? send_write(j) : send_read(j));
        return;
    }
    case JOB_CLOSE_SRC: {
        const int32_t fd = j->part_fd;
        j->part_fd = -1;
        go(j, send_close(j, JOB_CLOSE_PART, fd));
        return;
    }
    case JOB_CLOSE_PART:
        /* Closing is what makes the written bytes the file's (fs-fat writes
         * the directory entry then); a close that failed leaves a copy that
         * is not known to be whole. */
        if (!ok) {
            fail(j, code);
            return;
        }
        go(j, send_verify(j));
        return;
    case JOB_RENAME:
        if (!ok) {
            fail(j, code);
            return;
        }
        j->part_made = 0;
        finish(j, WASMOS_ERR_NONE);
        return;
    case JOB_UNLINK:
        finish(j,
               ok                                ? WASMOS_ERR_NONE
               : code == WASMOS_ERR_FS_NOT_FOUND ? WASMOS_ERR_APPREG_NOT_INSTALLED
                                                 : code);
        return;
    case JOB_UNDO_SRC:
    case JOB_UNDO_PART:
    case JOB_UNDO_UNLINK:
        undo(j);
        return;
    case JOB_VERIFY:
    case JOB_IDLE:
        return;
    }
}

/* Take the parameters every job has, and the transfer buffer. */
static int32_t begin(appreg_job_t* j, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                     int32_t fs_endpoint, int32_t proc_endpoint, const char* dir, const char* file,
                     appreg_job_done_fn done, void* user) {
    if (!j || !loop || !done || !dir || dir[0] != '/' || j->step != JOB_IDLE)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    if (!file[0] || strchr(file, '/') || !ends_with_wap(file))
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    for (const char* c = file; *c; ++c)
        if ((unsigned char)*c < 0x20u || *c == 0x7F)
            return WASMOS_ERR_APPREG_BAD_REQUEST; /* a name no listing can show */
    j->loop = loop;
    j->reply_endpoint = reply_endpoint;
    j->fs_endpoint = fs_endpoint;
    j->proc_endpoint = proc_endpoint;
    j->done = done;
    j->user = user;
    j->status = WASMOS_ERR_NONE;
    j->trust = 0;
    j->dir = dup_cat(dir, "", "");
    j->target = dup_cat(dir, "/", file);
    if (!j->dir || !j->target) {
        reset(j);
        return WASMOS_NOMEM;
    }
    j->buffer = wasmos_xfer_buffer_acquire(JOB_CHUNK);
    if (j->buffer < 0) {
        reset(j);
        return WASMOS_NOMEM;
    }
    j->grant = wasmos_xfer_buffer_borrow(
        fs_endpoint, j->buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (j->grant < 0) {
        reset(j);
        return WASMOS_ERR_FS_BUFFER;
    }
    return WASMOS_ERR_NONE;
}

int32_t appreg_job_install(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                           int32_t fs_endpoint, int32_t proc_endpoint, const char* dir,
                           const char* source, appreg_job_done_fn done, void* user) {
    if (!source || source[0] != '/')
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    const char* file = strrchr(source, '/') + 1;
    int32_t rc =
        begin(job, loop, reply_endpoint, fs_endpoint, proc_endpoint, dir, file, done, user);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    job->source = dup_cat(source, "", "");
    job->part = dup_cat(job->target, PART_SUFFIX, "");
    if (!job->source || !job->part) {
        reset(job);
        return WASMOS_NOMEM;
    }
    if (strcmp(job->source, job->target) == 0 || strcmp(job->source, job->part) == 0) {
        reset(job); /* installing a package over itself would truncate it */
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    }
    rc = send_path(job, JOB_MKDIR, FS_IPC_MKDIR_REQ, job->dir, 0);
    if (rc != WASMOS_ERR_NONE)
        reset(job);
    return rc;
}

int32_t appreg_job_remove(appreg_job_t* job, wasmos_sys_event_loop_t* loop, int32_t reply_endpoint,
                          int32_t fs_endpoint, const char* dir, const char* file,
                          appreg_job_done_fn done, void* user) {
    if (!file)
        return WASMOS_ERR_APPREG_BAD_REQUEST;
    int32_t rc = begin(job, loop, reply_endpoint, fs_endpoint, -1, dir, file, done, user);
    if (rc != WASMOS_ERR_NONE)
        return rc;
    rc = send_path(job, JOB_UNLINK, FS_IPC_UNLINK_REQ, job->target, 0);
    if (rc != WASMOS_ERR_NONE)
        reset(job);
    return rc;
}

void appreg_job_tick(appreg_job_t* j, int32_t now, int32_t stall_ticks) {
    if (!j || j->step == JOB_IDLE)
        return;
    if (j->retry_at != 0) {
        if (now - j->retry_at < 0)
            return;
        j->retry_at = 0;
        const int32_t rc = resend(j);
        if (rc == WASMOS_ERR_NONE)
            return;
        if (j->step >= JOB_UNDO_SRC)
            undo(j);
        else if (j->step == JOB_MKDIR || j->step == JOB_OPEN_SRC || j->step == JOB_UNLINK)
            finish(j, rc);
        else
            fail(j, rc);
        return;
    }
    if (j->request_id <= 0 || now - j->sent_at <= stall_ticks)
        return;
    /* TODO(#623): the cancel only stops tracking the request, and fs-manager
     * may still carry it out: a late OPEN leaves an fd nothing closes (or a
     * .part file after the undo's UNLINK), a stalled CLOSE is not sent again,
     * and a late RENAME installs a package this job reports as timed out. */
    wasmos_sys_intent_cancel(j->loop, j->request_id);
    j->request_id = 0;
    if (j->step == JOB_VERIFY)
        wasmos_app_verify_release(&j->verify);
    if (j->step >= JOB_UNDO_SRC)
        undo(j);
    else if (j->step == JOB_MKDIR || j->step == JOB_OPEN_SRC || j->step == JOB_UNLINK)
        finish(j, WASMOS_TIMEOUT);
    else
        fail(j, WASMOS_TIMEOUT);
}
