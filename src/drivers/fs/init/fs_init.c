/* fs_init.c - Initramfs (init-FS) WASM filesystem driver.
 * Serves files from a flat WASMOS initfs image embedded in the boot modules.
 * Used as the early-boot filesystem before the FAT driver finds the ATA disk;
 * exposes the same FS_IPC_OPEN_REQ / FS_IPC_READ_REQ interface as fs_fat, as
 * plain IPC and as the backend protocol on completion channels
 * (docs/architecture/33-completion-ports.md, "The backend protocol"), whose
 * clients it admits by the trust rule of fs_backend_trust.h. */
#include <stdint.h>
#include "stdio.h"
#include "string.h"
#include "fs_backend_trust.h"
#include "wasmos/api.h"
#include "wasmos/chan.h"
#include "wasmos/fs_listing.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define INITFS_MAX_OPEN_FILES 16
#define INITFS_MAX_FILES 128
#define INITFS_MAX_DIRS 128
#define INITFS_PATH_MAX 112
#define INITFS_NAME_MAX 64

typedef struct {
    int32_t in_use;
    int32_t entry_index;
    int32_t offset;
} initfs_fd_t;

typedef struct {
    int32_t in_use;
    int32_t entry_index;
    int32_t size;
    int32_t dir_index;
    char path[INITFS_PATH_MAX];
    char name[INITFS_NAME_MAX];
} initfs_file_t;

typedef struct {
    int32_t in_use;
    int32_t parent_index;
    char path[INITFS_PATH_MAX];
    char name[INITFS_NAME_MAX];
} initfs_dir_t;

static int32_t g_proc_endpoint = -1;
static int32_t g_fs_endpoint = -1;
/* The `fs.vfs` resolution's endpoint: its answers and name events. */
static int32_t g_reply_endpoint = -1;
static wasmos_sys_chan_service_t g_svc;
static fs_backend_trust_t g_trust;
static initfs_fd_t g_open_files[INITFS_MAX_OPEN_FILES];
static initfs_file_t g_files[INITFS_MAX_FILES];
static initfs_dir_t g_dirs[INITFS_MAX_DIRS];
static int32_t g_file_count = 0;
static int32_t g_dir_count = 0;

static void console_write(const char* s) {
    if (s) {
        (void)printf("%s", s);
    }
}

/* This driver's mount name, written into the buffer fs-manager supplies with its
 * FSMGR_IPC_BACKEND_INFO_REQ. Returns the length written, 0 on failure -- which
 * fs-manager treats as a malformed reply and refuses to register. */
static const char g_mount_name[] = "init";

static int32_t initfs_write_mount_name(int32_t buffer_id) {
    int32_t len = (int32_t)(sizeof(g_mount_name) - 1u);
    if (buffer_id <= 0 || wasmos_xfer_buffer_write(buffer_id, g_mount_name, len, 0) != 0) {
        return 0;
    }
    return len;
}

/* Returns WASMOS_ERR_NONE, or the packed reason the path could not be read. */
static wasmos_error_code_t copy_path_from_xfer_buffer(int32_t buffer_id, int32_t path_len,
                                                      char* out, uint32_t out_len) {
    if (!out || out_len == 0 || path_len <= 0 || buffer_id <= 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (path_len >= (int32_t)out_len) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    /* Owner-push: the client owns buffer_id and granted this backend READ (via
     * fs-manager's reborrow); read the path directly by buffer_id. */
    if (wasmos_xfer_buffer_read(buffer_id, out, path_len, 0) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    if (wasmos_sync_user_read(addr_cast(int32_t, out), path_len) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    out[path_len] = '\0';
    return WASMOS_ERR_NONE;
}

static int initfs_has_init_prefix(const char* s) {
    return s[0] && (s[0] == 'i' || s[0] == 'I') && s[1] && (s[1] == 'n' || s[1] == 'N') && s[2] &&
           (s[2] == 'i' || s[2] == 'I') && s[3] && (s[3] == 't' || s[3] == 'T') && s[4] == '/';
}

static int initfs_normalize_input_path(const char* in, char* out, uint32_t out_len) {
    uint32_t ri = 0;
    uint32_t wi = 0;
    if (!in || !out || out_len < 2) {
        return -1;
    }
    while (in[ri] == '/') {
        ri++;
    }
    if (initfs_has_init_prefix(in + ri)) {
        ri += 5;
    }
    while (in[ri] != '\0' && wi + 1 < out_len) {
        out[wi++] = in[ri++];
    }
    out[wi] = '\0';
    return wi > 0 ? 0 : -1;
}

static int initfs_build_absolute_path(int32_t cwd_dir, const char* input, char* out,
                                      uint32_t out_len) {
    char norm[INITFS_PATH_MAX];
    const char* cwd = g_dirs[cwd_dir].path;
    if (!input || !out || out_len == 0) {
        return -1;
    }
    out[0] = '\0';
    if (input[0] == '/' || initfs_has_init_prefix(input) || strcasecmp(input, "init") == 0) {
        return initfs_normalize_input_path(input, out, out_len);
    }
    if (initfs_normalize_input_path(input, norm, sizeof(norm)) != 0) {
        return -1;
    }
    if (cwd[0] == '\0') {
        str_copy(out, out_len, norm);
        return 0;
    }
    if ((uint32_t)snprintf(out, out_len, "%s/%s", cwd, norm) >= out_len) {
        return -1;
    }
    return 0;
}

static int32_t dir_find_by_path(const char* path) {
    for (int32_t i = 0; i < g_dir_count; ++i) {
        if (g_dirs[i].in_use && strcasecmp(g_dirs[i].path, path) == 0) {
            return i;
        }
    }
    return -1;
}

static int32_t dir_add(const char* path, int32_t parent_index, const char* name) {
    if (g_dir_count >= INITFS_MAX_DIRS) {
        return -1;
    }
    initfs_dir_t* d = &g_dirs[g_dir_count];
    d->in_use = 1;
    d->parent_index = parent_index;
    str_copy(d->path, sizeof(d->path), path ? path : "");
    str_copy(d->name, sizeof(d->name), name ? name : "");
    g_dir_count++;
    return g_dir_count - 1;
}

static int32_t dir_ensure_path(const char* full_path, int32_t* out_parent_dir) {
    char scratch[INITFS_PATH_MAX];
    char prefix[INITFS_PATH_MAX];
    int32_t parent = 0;
    int32_t len = 0;

    if (!full_path || !out_parent_dir) {
        return -1;
    }
    str_copy(scratch, sizeof(scratch), full_path);
    len = (int32_t)strlen(scratch);
    for (int32_t i = 0; i <= len; ++i) {
        if (scratch[i] != '/' && scratch[i] != '\0') {
            continue;
        }
        if (scratch[i] == '\0') {
            *out_parent_dir = parent;
            return 0;
        }
        scratch[i] = '\0';
        str_copy(prefix, sizeof(prefix), scratch);
        int32_t existing = dir_find_by_path(prefix);
        if (existing < 0) {
            const char* base = prefix;
            for (int32_t j = 0; prefix[j] != '\0'; ++j) {
                if (prefix[j] == '/') {
                    base = &prefix[j + 1];
                }
            }
            existing = dir_add(prefix, parent, base);
            if (existing < 0) {
                return -1;
            }
        }
        parent = existing;
        scratch[i] = '/';
    }
    return -1;
}

static int initfs_build_index(void) {
    int32_t count = wasmos_initfs_entry_count();
    if (count < 0) {
        return -1;
    }

    g_file_count = 0;
    g_dir_count = 0;
    if (dir_add("", -1, "") < 0) {
        return -1;
    }

    for (int32_t i = 0; i < count; ++i) {
        char raw_path[INITFS_PATH_MAX];
        char norm_path[INITFS_PATH_MAX];
        int32_t raw_len =
            wasmos_initfs_entry_name(i, addr_cast(int32_t, raw_path), (int32_t)sizeof(raw_path));
        if (raw_len <= 0 || raw_len >= (int32_t)sizeof(raw_path)) {
            continue;
        }
        if (wasmos_sync_user_read(addr_cast(int32_t, raw_path), raw_len + 1) != 0) {
            continue;
        }
        raw_path[raw_len] = '\0';
        if (initfs_normalize_input_path(raw_path, norm_path, sizeof(norm_path)) != 0) {
            continue;
        }
        int32_t size = wasmos_initfs_entry_size(i);
        if (size < 0) {
            continue;
        }
        int32_t parent_dir = 0;
        if (dir_ensure_path(norm_path, &parent_dir) != 0) {
            continue;
        }
        if (g_file_count >= INITFS_MAX_FILES) {
            break;
        }
        initfs_file_t* f = &g_files[g_file_count];
        f->in_use = 1;
        f->entry_index = i;
        f->size = size;
        f->dir_index = parent_dir;
        str_copy(f->path, sizeof(f->path), norm_path);
        const char* base = f->path;
        for (int32_t j = 0; f->path[j] != '\0'; ++j) {
            if (f->path[j] == '/') {
                base = &f->path[j + 1];
            }
        }
        str_copy(f->name, sizeof(f->name), base);
        g_file_count++;
    }
    return 0;
}

static int32_t initfs_find_file_path_exact(const char* norm_path) {
    for (int32_t i = 0; i < g_file_count; ++i) {
        if (g_files[i].in_use && strcasecmp(g_files[i].path, norm_path) == 0) {
            return i;
        }
    }
    return -1;
}

static int32_t initfs_find_file_by_basename_unique(const char* name) {
    int32_t match = -1;
    for (int32_t i = 0; i < g_file_count; ++i) {
        if (!g_files[i].in_use) {
            continue;
        }
        if (strcasecmp(g_files[i].name, name) != 0) {
            continue;
        }
        if (match >= 0) {
            return -1;
        }
        match = i;
    }
    return match;
}

static int32_t initfs_find_file_record(int32_t cwd_dir, const char* path) {
    char full[INITFS_PATH_MAX];
    if (initfs_build_absolute_path(cwd_dir, path, full, sizeof(full)) != 0) {
        return -1;
    }
    int32_t idx = initfs_find_file_path_exact(full);
    if (idx >= 0) {
        return idx;
    }
    if (!strchr(full, '/')) {
        return initfs_find_file_by_basename_unique(full);
    }
    return -1;
}

static int32_t initfs_fd_alloc(int32_t file_index) {
    for (int32_t i = 0; i < INITFS_MAX_OPEN_FILES; ++i) {
        if (!g_open_files[i].in_use) {
            g_open_files[i].in_use = 1;
            g_open_files[i].entry_index = file_index;
            g_open_files[i].offset = 0;
            return i + 3;
        }
    }
    return -1;
}

static initfs_fd_t* initfs_fd_lookup(int32_t fd) {
    if (fd < 3 || fd >= (3 + INITFS_MAX_OPEN_FILES)) {
        return 0;
    }
    if (!g_open_files[fd - 3].in_use) {
        return 0;
    }
    return &g_open_files[fd - 3];
}

/* Offer the entries of `dir` (an index into g_dirs; 0 is the image root) to
 * `listing`: subdirectories first, then files, each in table order -- the
 * order the listing's cursor counts in.
 *
 * The directory is the one the request named, not one this driver remembers:
 * fs-manager owns the working directory and resolves it to a path before
 * forwarding, so a listing depends on the request alone. */
static void offer_init_listing(fs_listing_t* listing, int32_t dir) {
    for (int32_t i = 0; i < g_dir_count; ++i) {
        if (!g_dirs[i].in_use || i == 0 || g_dirs[i].parent_index != dir) {
            continue;
        }
        if (!fs_listing_add(
                listing, g_dirs[i].name, (uint32_t)strlen(g_dirs[i].name), FS_LISTING_DIR)) {
            return;
        }
    }
    for (int32_t i = 0; i < g_file_count; ++i) {
        if (!g_files[i].in_use || g_files[i].dir_index != dir) {
            continue;
        }
        if (!fs_listing_add(
                listing, g_files[i].name, (uint32_t)strlen(g_files[i].name), FS_LISTING_FILE)) {
            return;
        }
    }
}

/* Resolve `path` to an index into g_dirs, 0 being the image root.
 *
 * Every path arrives absolute: fs-manager owns the working directory and
 * resolves it, including "." and "..", before forwarding. So this walks from the
 * root and needs no position of its own to interpret the name against.
 *
 * Returns WASMOS_ERR_NONE, or the packed reason the path names no directory. */
static wasmos_error_code_t resolve_dir_path(int32_t* out_dir, const char* path) {
    char full[INITFS_PATH_MAX];
    if (!out_dir) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (!path || path[0] == '\0' || strcasecmp(path, "/") == 0 || strcasecmp(path, "init") == 0 ||
        strcasecmp(path, "/init") == 0) {
        *out_dir = 0;
        return WASMOS_ERR_NONE;
    }
    if (initfs_build_absolute_path(0, path, full, sizeof(full)) != 0) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    int32_t dir_index = dir_find_by_path(full);
    if (dir_index < 0) {
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    *out_dir = dir_index;
    return WASMOS_ERR_NONE;
}

/* --- requests, served alike on IPC and on a channel ---------------------- */

/* STAT `path`: its size (>= 0) and, in *out_mode, a POSIX-shaped mode, or the
 * packed reason it names nothing.
 *
 * The TYPE bits are the load-bearing part: fs-manager reads them to decide
 * whether a chdir target is a directory, and libc's S_ISDIR reads them for a
 * caller. This image is read-only, so the permission bits carry no write bit
 * for anyone. Files are checked before directories only because the two
 * spaces are disjoint; a path is one or the other, never both. */
static int32_t initfs_stat(const char* path, int32_t* out_mode) {
    int32_t file_index = initfs_find_file_record(0, path);
    int32_t dir_index = 0;
    if (file_index >= 0) {
        *out_mode = (int32_t)(0x8000u | 0444u); /* S_IFREG */
        return g_files[file_index].size;
    }
    if (resolve_dir_path(&dir_index, path) == WASMOS_ERR_NONE) {
        *out_mode = (int32_t)(0x4000u | 0555u); /* S_IFDIR */
        return 0;
    }
    return WASMOS_ERR_FS_NOT_FOUND;
}

/* OPEN `path`: a new fd, or the packed reason there is none. */
static int32_t initfs_open(const char* path) {
    int32_t file_index = initfs_find_file_record(0, path);
    if (file_index < 0) {
        return WASMOS_ERR_FS_NOT_FOUND;
    }
    int32_t fd = initfs_fd_alloc(file_index);
    return fd >= 0 ? fd : WASMOS_ERR_FS_NO_FD;
}

/* CLOSE `fd_num`: 0, or WASMOS_ERR_FS_BAD_FD. */
static int32_t initfs_close(int32_t fd_num) {
    initfs_fd_t* fd = initfs_fd_lookup(fd_num);
    if (!fd) {
        return WASMOS_ERR_FS_BAD_FD;
    }
    fd->in_use = 0;
    fd->entry_index = -1;
    fd->offset = 0;
    return 0;
}

/* Where a READ's bytes go: `n` bytes of `src` at offset `at` of the result.
 * Returns 0 or the packed reason the write failed. */
typedef int32_t (*initfs_sink_fn)(void* ctx, uint32_t at, const void* src, uint32_t n);

/* READ at most `max` bytes of `fd_num` from its position into `sink`,
 * clamped to the transfer limit (wasmos_xfer_buffer_size) and to the file's
 * end. Returns the bytes read (0 at the end) and advances the position by
 * them, or the packed reason the read failed, leaving the position. */
static int32_t initfs_read(int32_t fd_num, int32_t max, initfs_sink_fn sink, void* ctx) {
    initfs_fd_t* fd = initfs_fd_lookup(fd_num);
    uint8_t tmp[512];
    int32_t total = 0;
    if (!fd) {
        return WASMOS_ERR_FS_BAD_FD;
    }
    if (max < 0) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    initfs_file_t* file = &g_files[fd->entry_index];
    if (fd->offset >= file->size) {
        return 0;
    }
    int32_t limit = wasmos_xfer_buffer_size();
    int32_t remaining = file->size - fd->offset;
    if (max > limit) {
        max = limit;
    }
    if (max > remaining) {
        max = remaining;
    }
    while (total < max) {
        int32_t chunk = max - total;
        if (chunk > (int32_t)sizeof(tmp)) {
            chunk = (int32_t)sizeof(tmp);
        }
        int32_t copied = wasmos_initfs_entry_copy(
            file->entry_index, addr_cast(int32_t, tmp), chunk, fd->offset + total);
        if (copied < 0) {
            return WASMOS_ERR_FS_IO;
        }
        if (copied == 0) {
            break;
        }
        int32_t rc = sink(ctx, (uint32_t)total, tmp, (uint32_t)copied);
        if (rc != 0) {
            return rc;
        }
        total += copied;
    }
    fd->offset += total;
    return total;
}

/* --- plain IPC -------------------------------------------------------------- */

static int32_t initfs_ipc_sink(void* ctx, uint32_t at, const void* src, uint32_t n) {
    int32_t buffer_id = *(const int32_t*)ctx;
    return wasmos_xfer_buffer_write(buffer_id, src, (int32_t)n, (int32_t)at) == 0
               ? 0
               : WASMOS_ERR_FS_BUFFER;
}

/* Answer the IPC BACKEND_INFO `m`: kind=PSEUDO, fs_type=INITFS and this
 * driver's mount name, written into the buffer fs-manager supplied (arg0):
 * fs-manager is the CLIENT of this exchange and owns any buffer it carries
 * (architecture/12), so this driver writes into a grant and owns nothing.
 * `kind` places this backend outside the block-backed set and `fs_type` names
 * the filesystem, both as values rather than as a case at the naming site.
 *
 * The last argument is the length of the DEVICE ID that would follow the name,
 * and it is 0: the initfs is an image in memory and sits on no block device,
 * so `mount` names no device for it. That is an absence, not an unknown. */
static void initfs_answer_ipc_info(const wasmos_ipc_message_t* m) {
    (void)wasmos_ipc_send(m->source,
                          g_fs_endpoint,
                          FSMGR_IPC_BACKEND_INFO_RESP,
                          m->request_id,
                          FSMGR_BACKEND_PSEUDO,
                          FS_TYPE_INITFS,
                          initfs_write_mount_name(m->arg0),
                          0);
}

/* Serve one request message and answer it; a request type this backend does
 * not serve is answered WASMOS_ERR_FS_UNSUPPORTED. A message only the kernel
 * sends (abi/opcodes.yaml `sender: kernel`: a hangup, an offer) is no request
 * and is never answered. */
static void initfs_serve_ipc(const wasmos_ipc_message_t* m) {
    int32_t type = m->type;
    if (wasmos_opcode_kernel_only((uint32_t)type)) {
        return;
    }
    /* `status` is the reply code arg: a datum (>= 0) or a packed reason. It
     * defaults to UNSUPPORTED so an unmatched request type says so.
     * `resp_arg1..3` are the reply's further values. */
    int32_t status = WASMOS_ERR_FS_UNSUPPORTED;
    int32_t resp_arg1 = 0;
    int32_t resp_arg2 = 0;
    int32_t resp_arg3 = 0;

    if (type == FS_IPC_STAT_REQ || type == FS_IPC_OPEN_REQ) {
        /* The path is in the client's buffer: arg2 = buffer_id, arg0 =
         * path_len. */
        char path[INITFS_PATH_MAX];
        wasmos_error_code_t path_err =
            copy_path_from_xfer_buffer(m->arg2, m->arg0, path, sizeof(path));
        if (path_err != WASMOS_ERR_NONE) {
            status = path_err;
        } else if (type == FS_IPC_STAT_REQ) {
            status = initfs_stat(path, &resp_arg1);
        } else {
            status = initfs_open(path);
        }
    } else if (type == FS_IPC_READ_REQ) {
        int32_t buffer_id = m->arg2;
        status = initfs_read(m->arg0, m->arg1, initfs_ipc_sink, &buffer_id);
    } else if (type == FS_IPC_CLOSE_REQ) {
        status = initfs_close(m->arg0);
    } else if (type == FS_IPC_READDIR_REQ) {
        /* READDIR carries a descriptor and the directory to list in the
         * sender's buffer (arg0 = their size, arg2 = buffer id), and the
         * listing goes into the client's buffer it names
         * (wasmos/fs_listing.h). Resolved per request: this driver keeps no
         * working directory, so nothing has to precede the listing to make it
         * name the right place. */
        fs_listing_t listing;
        char name[INITFS_PATH_MAX];
        uint32_t name_len = 0;
        int32_t dir = 0;
        status = fs_listing_begin(&listing,
                                  m->arg2,
                                  m->arg0,
                                  wasmos_ipc_endpoint_owner(m->source),
                                  name,
                                  (uint32_t)sizeof(name),
                                  &name_len);
        if (status == (int32_t)WASMOS_ERR_NONE) {
            status = resolve_dir_path(&dir, name);
        }
        if (status == (int32_t)WASMOS_ERR_NONE) {
            offer_init_listing(&listing, dir);
            status = fs_listing_status(&listing);
        }
        if (status == (int32_t)WASMOS_ERR_NONE) {
            fs_listing_reply(&listing, &resp_arg1, &resp_arg2, &resp_arg3);
        }
    } else if (type == FS_IPC_READY_REQ) {
        status = 0;
    }
    (void)wasmos_ipc_send(m->source,
                          g_fs_endpoint,
                          status >= 0 ? FS_IPC_RESP : FS_IPC_ERROR,
                          m->request_id,
                          status,
                          resp_arg1,
                          resp_arg2,
                          resp_arg3);
}

/* --- the channel -------------------------------------------------------- */

typedef struct {
    wasmos_sys_chan_service_t* svc;
    wasmos_sys_chan_req_ref_t ref;
} initfs_chan_sink_t;

static int32_t initfs_chan_sink(void* ctx, uint32_t at, const void* src, uint32_t n) {
    const initfs_chan_sink_t* s = (const initfs_chan_sink_t*)ctx;
    return wasmos_sys_chan_result_write(s->svc, s->ref, at, src, n);
}

/* The path of a path request (wasmos_fs_path_req_t and the path after it),
 * NUL-terminated in `out`. Returns WASMOS_ERR_NONE, or the packed reason the
 * payload names no path that fits. */
static int32_t initfs_chan_path(const wasmos_sys_chan_req_t* req, char* out, uint32_t cap) {
    wasmos_fs_path_req_t h;
    if (req->length < (uint32_t)sizeof(h)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    memcpy(&h, req->payload, sizeof(h));
    if (h.path_len == 0u || h.path_len > req->length - (uint32_t)sizeof(h)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (h.path_len >= cap) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    memcpy(out, req->payload + sizeof(h), h.path_len);
    out[h.path_len] = '\0';
    return WASMOS_ERR_NONE;
}

/* The fd of an fd request (wasmos_fs_fd_req_t), or -1 for a payload too
 * short to hold one (which no fd matches). */
static int32_t initfs_chan_fd(const wasmos_sys_chan_req_t* req) {
    wasmos_fs_fd_req_t h;
    if (req->length < (uint32_t)sizeof(h)) {
        return -1;
    }
    memcpy(&h, req->payload, sizeof(h));
    return (int32_t)h.fd;
}

/* READDIR on a channel: a wasmos_fs_readdir_req_t and the mount-relative path
 * after it (empty: the image root); the listing goes into the request's result
 * target, inline or at the range's offset, and the completion carries
 * reply[1] bytes, reply[2] entries, reply[3] the next cursor (doc 33,
 * "Completion encoding"). */
static void initfs_chan_readdir(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req) {
    wasmos_fs_readdir_req_t h = {0, 0};
    wasmos_sys_chan_result_target_t target;
    uint8_t sink[FSBT_LIMIT_INLINE_BYTES];
    char path[INITFS_PATH_MAX];
    fs_listing_t listing;
    uint32_t reply[4] = {0, 0, 0, 0};
    int32_t dir = 0;
    int32_t status = WASMOS_ERR_NONE;

    if (req->length < (uint32_t)sizeof(h)) {
        status = WASMOS_ERR_FS_BAD_ARGS;
    } else {
        memcpy(&h, req->payload, sizeof(h));
        if (h.path_len > req->length - (uint32_t)sizeof(h)) {
            status = WASMOS_ERR_FS_BAD_ARGS;
        } else if (h.path_len >= sizeof(path)) {
            status = WASMOS_ERR_FS_PATH_TOO_LONG;
        } else {
            memcpy(path, req->payload + sizeof(h), h.path_len);
            path[h.path_len] = '\0';
            status = resolve_dir_path(&dir, path);
        }
    }
    if (status == WASMOS_ERR_NONE) {
        status = wasmos_sys_chan_result_target(svc, req->ref, &target);
    }
    if (status != WASMOS_ERR_NONE) {
        (void)wasmos_sys_chan_complete(svc, req->ref, status, 0, 0, 0);
        return;
    }
    if (target.kind == WASMOS_CHAN_RESULT_INLINE) {
        uint32_t cap = target.capacity < sizeof(sink) ? target.capacity : (uint32_t)sizeof(sink);
        fs_listing_init_inline(&listing, sink, cap, h.cursor);
    } else {
        fs_listing_init_buffer(
            &listing, (int32_t)target.buffer_id, target.offset, target.capacity, h.cursor);
    }
    offer_init_listing(&listing, dir);
    status = fs_listing_status(&listing);
    if (status != WASMOS_ERR_NONE) {
        (void)wasmos_sys_chan_complete(svc, req->ref, status, 0, 0, 0);
        return;
    }
    int32_t bytes = 0, entries = 0, next = 0;
    fs_listing_reply(&listing, &bytes, &entries, &next);
    reply[1] = (uint32_t)bytes;
    reply[2] = (uint32_t)entries;
    reply[3] = (uint32_t)next;
    (void)wasmos_sys_chan_complete(svc,
                                   req->ref,
                                   0,
                                   reply,
                                   target.kind == WASMOS_CHAN_RESULT_INLINE ? sink : 0,
                                   (uint32_t)bytes);
}

/* The service's on_request. Every request completes inside it: the image is
 * in memory and nothing waits. An opcode outside the backend protocol (an
 * FSMGR_IPC_* administration opcode, anything else) completes
 * WASMOS_ERR_CHAN_BAD_REQUEST, from anyone (doc 33, "Request payloads"). Every
 * protocol request but BACKEND_INFO is served only from the `fs.vfs` holder's
 * context (fsbt_may_serve): it waits in its SQ while the name is unbound and
 * completes WASMOS_ERR_FS_NOT_AUTHORIZED from any other context. FS_IPC_*
 * requests this read-only backend does not serve complete
 * WASMOS_ERR_FS_UNSUPPORTED, as on IPC. */
static int32_t initfs_on_request(wasmos_sys_chan_service_t* svc, const wasmos_sys_chan_req_t* req,
                                 void* user) {
    (void)user;
    uint32_t reply[4] = {0, 0, 0, 0};
    int32_t status = WASMOS_ERR_FS_UNSUPPORTED;
    char path[INITFS_PATH_MAX];

    if (req->opcode != FSMGR_IPC_BACKEND_INFO_REQ) {
        if (req->opcode != WASMOS_IPC_SHUTDOWN_REQ &&
            (req->opcode < FS_IPC_OPEN_REQ || req->opcode >= FSMGR_IPC_BACKEND_INFO_REQ)) {
            (void)wasmos_sys_chan_complete(svc, req->ref, WASMOS_ERR_CHAN_BAD_REQUEST, 0, 0, 0);
            return 0;
        }
        int32_t serve = fsbt_may_serve(&g_trust, req->client_context);
        if (serve == WASMOS_SYS_CHAN_DEFER) {
            return serve;
        }
        if (serve != 0) {
            (void)wasmos_sys_chan_complete(svc, req->ref, serve, 0, 0, 0);
            return 0;
        }
    }

    switch (req->opcode) {
    case FSMGR_IPC_BACKEND_INFO_REQ: {
        fsbt_info_t info;
        memset(&info, 0, sizeof(info));
        info.kind = FSBT_INFO_CHAN;
        info.context = req->client_context;
        info.ref = req->ref;
        (void)fsbt_backend_info(&g_trust, &info);
        return 0;
    }
    case FS_IPC_READDIR_REQ:
        initfs_chan_readdir(svc, req);
        return 0;
    case FS_IPC_READ_REQ: {
        initfs_chan_sink_t sink = {svc, req->ref};
        status = initfs_read(initfs_chan_fd(req),
                             req->result_max > (uint32_t)INT32_MAX ? INT32_MAX
                                                                   : (int32_t)req->result_max,
                             initfs_chan_sink,
                             &sink);
        if (status >= 0) {
            reply[0] = (uint32_t)status;
            status = 0;
        }
        break;
    }
    case FS_IPC_STAT_REQ:
    case FS_IPC_OPEN_REQ:
        status = initfs_chan_path(req, path, sizeof(path));
        if (status == WASMOS_ERR_NONE) {
            int32_t mode = 0;
            status = req->opcode == FS_IPC_STAT_REQ ? initfs_stat(path, &mode) : initfs_open(path);
            reply[1] = (uint32_t)mode;
        }
        if (status >= 0) {
            reply[0] = (uint32_t)status;
            status = 0;
        }
        break;
    case FS_IPC_CLOSE_REQ:
        status = initfs_close(initfs_chan_fd(req));
        break;
    case FS_IPC_READY_REQ:
        status = 0;
        break;
    case WASMOS_IPC_SHUTDOWN_REQ:
        /* UNMOUNT is honoured only from the mount owner (doc 33, "What a
         * backend believes"); the image cannot be unmounted, so the owner is
         * answered as on IPC. */
        status = fsbt_may_unmount(&g_trust, req->client_context) ? WASMOS_ERR_FS_UNSUPPORTED
                                                                 : WASMOS_ERR_FS_NOT_AUTHORIZED;
        break;
    default:
        break;
    }
    (void)wasmos_sys_chan_complete(svc, req->ref, status, reply, 0, 0);
    return 0;
}

static int32_t initfs_on_open(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                              uint32_t context, void* user) {
    (void)svc;
    (void)user;
    return fsbt_on_open(&g_trust, chan, context);
}

static void initfs_on_drop(wasmos_sys_chan_service_t* svc, wasmos_sys_chan_svc_chan_t* chan,
                           uint32_t context, void* user) {
    (void)svc;
    (void)context;
    (void)user;
    fsbt_on_drop(&g_trust, chan);
}

static const wasmos_sys_chan_service_ops_t k_chan_ops = {
    initfs_on_open,
    initfs_on_request,
    initfs_on_drop,
};

/* --- the trust rule's side ------------------------------------------------ */

/* Answer a BACKEND_INFO, IPC or channel. The answer is the same whoever asked:
 * fs-init has no UNMOUNT, so the mount owner it names changes nothing it
 * serves. On a channel the result is the mount name followed by the source id,
 * which is empty (doc 33, "The backend protocol"). */
static void initfs_answer_info(void* user, const fsbt_info_t* info, int from_holder) {
    (void)user;
    (void)from_holder;
    if (info->kind == FSBT_INFO_IPC) {
        initfs_answer_ipc_info(&info->msg);
        return;
    }
    const uint32_t len = (uint32_t)(sizeof(g_mount_name) - 1u);
    const uint32_t reply[4] = {FSMGR_BACKEND_PSEUDO, FS_TYPE_INITFS, len, 0};
    (void)wasmos_sys_chan_complete(&g_svc, info->ref, 0, reply, g_mount_name, len);
}

/* The holder's first BACKEND_INFO is answered: fs-manager has registered the
 * mount, so no consumer observes this driver ready before it. The PM's ack is
 * not waited for (wasmos_sys_notify_ready_nowait): the PM may be reading a
 * module through fs-manager, which may be waiting for this backend. */
static void initfs_ready(void* user) {
    (void)user;
    (void)wasmos_sys_notify_ready_nowait(g_proc_endpoint);
}

static const fsbt_ops_t k_trust_ops = {initfs_answer_info, initfs_ready};

/* One message from the service endpoint: an offer or a hangup to the channel
 * service (and a hangup to the trust rule), a BACKEND_INFO to the trust rule,
 * a request served at once. */
static void initfs_on_service_message(const wasmos_ipc_message_t* m) {
    wasmos_sys_chan_msg_t cm;
    cm.type = (uint32_t)m->type;
    cm.source = (uint32_t)m->source;
    cm.arg0 = (uint32_t)m->arg0;
    cm.arg1 = (uint32_t)m->arg1;
    cm.arg2 = (uint32_t)m->arg2;
    cm.arg3 = (uint32_t)m->arg3;
    if (wasmos_sys_chan_service_on_message(&g_svc, &cm)) {
        return;
    }
    if (m->type == WASMOS_IPC_HANGUP) {
        fsbt_on_hangup(&g_trust, (uint32_t)m->arg0, (uint32_t)m->arg1);
        return;
    }
    if (m->type == FSMGR_IPC_BACKEND_INFO_REQ) {
        fsbt_info_t info;
        memset(&info, 0, sizeof(info));
        info.kind = FSBT_INFO_IPC;
        info.context = (uint32_t)wasmos_ipc_endpoint_owner(m->source);
        info.msg = *m;
        (void)fsbt_backend_info(&g_trust, &info);
        return;
    }
    initfs_serve_ipc(m);
}

/* Service entry point: index the kernel's built-in initfs image, register under
 * the fs.backend class, and serve FS_IPC_* requests against it forever, on
 * plain IPC and on completion channels (doc 33, "How each backend serves").
 *
 * All four parameters are ignored; proc_endpoint is overwritten from the
 * spawn-info contract, because every entry argument is passed as zero at spawn.
 *
 * This backend is READ-ONLY: the image is baked into the boot modules, so it
 * implements only OPEN / READ / CLOSE / READDIR / STAT. There is no write,
 * create or unlink path at all -- those opcodes are answered
 * WASMOS_ERR_FS_UNSUPPORTED. It is what serves paths before any on-disk volume
 * is mounted.
 *
 * The loop parks on one select set of the service endpoint (requests, offers,
 * hangups, BACKEND_INFO), the channel doorbell and the reply endpoint (the
 * `fs.vfs` resolution's answers and events), and serves every one of them from
 * the first turn: an offer is a message the kernel sends once, so none may be
 * received and dropped before the serving loop. Ready is signalled from the
 * trust rule, after the first BACKEND_INFO from the `fs.vfs` holder.
 *
 * On success this does not return. A bring-up failure parks the process in
 * wasmos_sys_ipc_recv_loop() instead of returning, so there is no failure status
 * on this path for a caller to observe. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    /* proc.endpoint comes from the spawn-info contract, not an entry arg. */
    g_proc_endpoint = wasmos_startup_proc_endpoint();

    g_fs_endpoint = wasmos_ipc_create_endpoint();
    g_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_fs_endpoint < 0 || g_reply_endpoint < 0) {
        console_write("[fs-init] endpoint create failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    if (initfs_build_index() != 0) {
        console_write("[fs-init] initfs index build failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_chan_limits_t limits;
    fsbt_limits(&limits, FSBT_RESERVE_DEFAULT);
    if (wasmos_sys_chan_service_init(&g_svc, &limits, &k_chan_ops, 0) != 0) {
        console_write("[fs-init] channel service init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    int32_t sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_fs_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_svc.doorbell) != 0 ||
        wasmos_ipc_select_add(sel, g_reply_endpoint) != 0) {
        console_write("[fs-init] select setup failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    /* The `fs.vfs` resolution starts before the class registration, so the
     * holder is being resolved by the time fs-manager can know this
     * backend. */
    fsbt_init(&g_trust, &k_trust_ops, 0, &g_svc, FSBT_RESERVE_DEFAULT);
    fsbt_hand_start(&g_trust, g_proc_endpoint, g_reply_endpoint);
    /* Register the initfs.rules name plus the fs.backend class with a unique
     * encoded (kind, unit) instance. fs-manager discovers backends via the
     * class + subscription and pulls mount info, so there is no push
     * registration here. Class registration needs the svc.class capability
     * (see linker.metadata).
     * TODO(#139): the registration waits for the process manager's answer on
     * a private reply endpoint of its own (wasmos/ipc.h): it discards nothing
     * of this backend's and the PM waits on nothing of its, so it closes no
     * loop, but no asynchronous registration form exists to replace it. */
    if (wasmos_svc_register_class(g_proc_endpoint,
                                  g_fs_endpoint,
                                  "initfs.rules",
                                  FSMGR_BACKEND_CLASS,
                                  FSMGR_BACKEND_INSTANCE(FSMGR_BACKEND_PSEUDO, 0),
                                  1) != 0) {
        console_write("[fs-init] register failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    console_write("[fs-init] fs.backend registered\n");

    for (;;) {
        fsbt_hand_turn(&g_trust);
        wasmos_sys_chan_service_poll(&g_svc);
        int32_t ready = wasmos_ipc_select_wait(sel);
        if (ready == g_fs_endpoint || ready == g_reply_endpoint) {
            wasmos_ipc_message_t m;
            if (wasmos_ipc_recv_message(ready, &m) < 0) {
                continue;
            }
            if (ready == g_reply_endpoint) {
                (void)fsbt_hand_on_message(&g_trust, &m);
            } else {
                initfs_on_service_message(&m);
            }
        }
    }
}
