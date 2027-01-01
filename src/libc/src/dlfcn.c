/* dlfcn.c - dlopen, dlsym, dlerror and dlclose over the dl_load and dl_sym host
 * calls (abi/hostcalls.yaml; docs/architecture/41-dynamic-libraries.md,
 * "dlopen").
 *
 * dlopen reads a library package into a transfer buffer it owns and offers it
 * to dl_load, answering what the kernel says is missing -- a NEEDED library,
 * loaded first by the same steps, or the library's data block, taken from
 * calloc -- until the library is linked. It then calls the library's start
 * function, data relocations and constructors itself, in ring 3; a host call
 * cannot run them.
 * The data block is never freed: a library stays loaded. */

#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wasmos/api.h"

#ifndef WASMOS_EXAMPLES_VOLUME
#error "WASMOS_EXAMPLES_VOLUME is a -D of libc's build (src/libc/BUILD.py)"
#endif

/* The directories a library name is looked for in, in order (doc 41,
 * "Naming and Search"), the process manager's list (pm_lib_search_dir,
 * src/kernel/process_manager_lib_search.c): the system's first, then
 * /user/lib and, in a configuration that builds the examples volume,
 * /examples/lib. A library a dlopened library needs is also looked for in the
 * directory that library was read from.
 * TODO(#1262): LIB_PATH, carried in the dl_load request, replaces the entries
 * after the system directory, with /examples/lib in its default. */
static const char* const k_dl_dirs[] = {
    "/wasmos/system/lib",
    "/user/lib",
#if WASMOS_EXAMPLES_VOLUME
    "/examples/lib",
#endif
};

#define DL_FIXED_DIRS ((uint32_t)(sizeof(k_dl_dirs) / sizeof(k_dl_dirs[0])))

/* Bytes of the package moved per read into the transfer buffer. */
#define DL_CHUNK 4096u

/* The deepest chain of libraries one dlopen loads, each needed by the one
 * before: more than the member windows a link set has (WARP_R3_MEMBER_MAX). */
#define DL_DEPTH_MAX 40u

static int32_t g_dl_error;
static int g_dl_reported = 1;
static char g_dl_name[WASMOS_DL_SONAME_MAX + 1u];
static char g_dl_message[192];

/* The libraries this dlopen is loading, outermost first: a NEEDED name among
 * them is a cycle. */
typedef struct {
    const char* names[DL_DEPTH_MAX];
    uint32_t count;
} dl_chain_t;

static void dl_fail(int32_t code, const char* name, size_t len) {
    g_dl_error = code;
    g_dl_reported = 0;
    if (len > WASMOS_DL_SONAME_MAX) {
        len = WASMOS_DL_SONAME_MAX;
    }
    memcpy(g_dl_name, name, len);
    g_dl_name[len] = '\0';
}

/* The soname of `file`: the part after its last '/'. */
static const char* dl_basename(const char* file) {
    const char* slash = strrchr(file, '/');
    return slash ? slash + 1 : file;
}

/* Reads the package at `path` into a new transfer buffer the caller owns and
 * must release. Returns the buffer id with *out_size set, or a negative packed
 * code: WASMOS_ERR_FS_NOT_FOUND or WASMOS_NOENT when there is no such file. */
static int32_t dl_read(const char* path, uint32_t* out_size) {
    struct stat st;
    int rc = stat(path, &st);
    if (rc != 0) {
        return rc < -1 ? rc : WASMOS_ERR_FS_BUFFER;
    }
    if (st.st_size == 0u) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return fd < -1 ? fd : WASMOS_ERR_FS_BUFFER;
    }
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)st.st_size);
    uint8_t* chunk = bid > 0 ? (uint8_t*)malloc(DL_CHUNK) : NULL;
    int32_t result = bid;
    if (bid > 0 && !chunk) {
        result = WASMOS_NOMEM;
    }
    uint32_t done = 0;
    while (result > 0 && done < st.st_size) {
        uint32_t want = st.st_size - done < DL_CHUNK ? st.st_size - done : DL_CHUNK;
        ssize_t got = read(fd, chunk, want);
        if (got <= 0) {
            result = WASMOS_ERR_FS_IO;
        } else if (wasmos_xfer_buffer_write(bid, chunk, (int32_t)got, (int32_t)done) != 0) {
            result = WASMOS_ERR_FS_BUFFER;
        } else {
            done += (uint32_t)got;
        }
    }
    free(chunk);
    (void)close(fd);
    if (result <= 0 && bid > 0) {
        (void)wasmos_xfer_buffer_release(bid);
    }
    *out_size = st.st_size;
    return result;
}

/* Whether `rc` from dl_read says there is no file there, the one answer that
 * moves the search on to the next directory (doc 41, "Naming and Search"). */
static int dl_absent(int32_t rc) {
    return rc == WASMOS_ERR_FS_NOT_FOUND || rc == WASMOS_NOENT;
}

/* Reads `soname` from the first search directory that has it, or `file` itself
 * when it is a path; `from_dir` (len bytes, may be 0) is searched last. */
static int32_t dl_find(const char* file, const char* soname, const char* from_dir,
                       size_t from_dir_len, uint32_t* out_size, char* path, size_t path_cap) {
    if (strchr(file, '/')) {
        if (strlen(file) >= path_cap) {
            return WASMOS_ERR_FS_PATH_TOO_LONG;
        }
        memcpy(path, file, strlen(file) + 1u);
        return dl_read(path, out_size);
    }
    size_t soname_len = strlen(soname);
    for (uint32_t step = 0; step <= DL_FIXED_DIRS; ++step) {
        const char* dir = step < DL_FIXED_DIRS ? k_dl_dirs[step] : from_dir;
        size_t dir_len = step < DL_FIXED_DIRS ? strlen(dir) : from_dir_len;
        if (!dir || dir_len + 1u + soname_len >= path_cap) {
            continue;
        }
        memcpy(path, dir, dir_len);
        path[dir_len] = '/';
        memcpy(path + dir_len + 1u, soname, soname_len + 1u);
        int32_t rc = dl_read(path, out_size);
        if (!dl_absent(rc)) {
            return rc;
        }
    }
    return WASMOS_ERR_DL_NOT_FOUND;
}

/* Loads `file` (a path or a soname) and what it needs; the handle, or a
 * negative packed code with the failure recorded for dlerror. */
static int32_t dl_load(const char* file, const char* from_dir, size_t from_dir_len,
                       dl_chain_t* chain) {
    const char* soname = dl_basename(file);
    size_t soname_len = strlen(soname);
    wasmos_dl_load_t req;
    memset(&req, 0, sizeof(req));
    req.version = WASMOS_DL_LOAD_VERSION;
    if (soname_len == 0u || soname_len > WASMOS_DL_SONAME_MAX) {
        dl_fail(WASMOS_ERR_DL_BAD_REQUEST, soname, soname_len);
        return WASMOS_ERR_DL_BAD_REQUEST;
    }
    memcpy(req.soname, soname, soname_len);
    req.soname_len = (uint32_t)soname_len;

    /* Loaded already: its handle, without reading the file. */
    int32_t rc = wasmos_dl_load(0, 0, &req);
    if (rc == 0 && req.status == WASMOS_DL_LOADED) {
        return (int32_t)req.handle;
    }
    if (rc != 0) {
        dl_fail(rc, soname, soname_len);
        return rc;
    }

    char path[256];
    uint32_t size = 0;
    int32_t bid = dl_find(file, soname, from_dir, from_dir_len, &size, path, sizeof(path));
    if (bid <= 0) {
        dl_fail(bid, soname, soname_len);
        return bid;
    }
    /* The directory the library was read from: where what it needs is looked
     * for last. */
    size_t dir_len = (size_t)(dl_basename(path) - path);
    dir_len = dir_len > 0u ? dir_len - 1u : 0u;
    chain->names[chain->count++] = soname;

    void* block = NULL;
    for (;;) {
        req.status = WASMOS_DL_LOADED;
        rc = wasmos_dl_load(bid, (int32_t)size, &req);
        if (rc != 0) {
            dl_fail(rc, soname, soname_len);
            break;
        }
        if (req.status == WASMOS_DL_LOADED) {
            break;
        }
        if (req.status == WASMOS_DL_NEED_MEMORY) {
            /* Zeroed, as the library's data and bss start out. A size the
             * address space cannot hold, aligned, is no memory. */
            free(block);
            block = NULL;
            size_t align = req.memory_align;
            if (align != 0u && (align & (align - 1u)) == 0u &&
                req.memory_size <= SIZE_MAX - align) {
                block = calloc(1u, (size_t)req.memory_size + align);
            }
            if (!block) {
                rc = WASMOS_NOMEM;
                dl_fail(rc, soname, soname_len);
                break;
            }
            uintptr_t at =
                ((uintptr_t)block + req.memory_align - 1u) & ~(uintptr_t)(req.memory_align - 1u);
            req.memory_base = (uint32_t)at;
            continue;
        }
        /* WASMOS_DL_NEED_LIBRARY: load it first, unless it is on the way. */
        char needed[WASMOS_DL_SONAME_MAX + 1u];
        memcpy(needed, req.needed, req.needed_len);
        needed[req.needed_len] = '\0';
        int cycle = chain->count >= DL_DEPTH_MAX;
        for (uint32_t i = 0; i < chain->count && !cycle; ++i) {
            cycle = strcmp(chain->names[i], needed) == 0;
        }
        if (cycle) {
            rc = WASMOS_ERR_DL_NEEDED_CYCLE;
            dl_fail(rc, needed, req.needed_len);
            break;
        }
        rc = dl_load(needed, path, dir_len, chain);
        if (rc < 0) {
            break;
        }
        rc = 0;
    }
    chain->count--;
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        free(block);
        return rc < 0 ? rc : WASMOS_ERR_DL_INSTANTIATE;
    }
    /* Dependencies are initialised, so its own start function, relocations and
     * constructors run now, in that order (doc 41, "Initialisation"). */
    if (req.start != 0u) {
        ((void (*)(void))(uintptr_t)req.start)();
    }
    if (req.relocs != 0u) {
        ((void (*)(void))(uintptr_t)req.relocs)();
    }
    if (req.ctors != 0u) {
        ((void (*)(void))(uintptr_t)req.ctors)();
    }
    return (int32_t)req.handle;
}

void* dlopen(const char* file, int mode) {
    (void)mode;
    if (!file) {
        g_dl_error = 0;
        return RTLD_DEFAULT;
    }
    dl_chain_t chain;
    chain.count = 0;
    int32_t rc = dl_load(file, NULL, 0u, &chain);
    if (rc <= 0) {
        return NULL;
    }
    g_dl_error = 0;
    return (void*)(uintptr_t)(uint32_t)rc;
}

void* dlsym(void* handle, const char* symbol) {
    uint32_t value = 0;
    size_t len = symbol ? strlen(symbol) : 0u;
    int32_t rc = len != 0u ? wasmos_dl_sym((int32_t)(uintptr_t)handle, symbol, (int32_t)len, &value)
                           : WASMOS_ERR_DL_UNRESOLVED;
    if (rc != 0) {
        dl_fail(rc, symbol ? symbol : "", len);
        return NULL;
    }
    g_dl_error = 0;
    return (void*)(uintptr_t)value;
}

char* dlerror(void) {
    if (g_dl_reported || g_dl_error == 0) {
        g_dl_reported = 1;
        return NULL;
    }
    g_dl_reported = 1;
    snprintf(g_dl_message,
             sizeof(g_dl_message),
             "%s: %s",
             g_dl_name,
             wasmos_strerror((wasmos_error_code_t)g_dl_error));
    return g_dl_message;
}

int dlclose(void* handle) {
    (void)handle;
    return 0;
}

int32_t wasmos_dlerror_code(void) {
    return g_dl_error;
}
