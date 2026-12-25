/* dlopen_probe - a position-independent main module that loads libraries into
 * itself while it runs (docs/architecture/41-dynamic-libraries.md, "dlopen").
 *
 * It loads /boot/examples/libdla.wlp by path. libdla needs libdlb.wlp, which
 * dlopen finds next to it and loads first. Then it calls into libdla through
 * dlsym's function pointers and reads libdla's data, and checks the failures:
 * a missing library, a package that is not a library, a library with an
 * unresolved import, a symbol no module has, and a symbol name longer than
 * the kernel looks up. One line per group of
 * checks, each value printed so a wrong one says which. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"

/* Called by libdla's constructor; exported (-pie links --export-dynamic). */
int dlopen_probe_scale(int x) {
    return 2 * x;
}

/* A symbol name one byte longer than dl_sym looks up. */
static char g_long_name[WASMOS_DL_SYMBOL_MAX + 1u];

static int add_one(int x) {
    return x + 1;
}

/* The packed code of the last failure, after printing its message. */
static int32_t failure(const char* what) {
    const char* why = dlerror();
    printf("dlopen_probe: %s: %s\n", what, why ? why : "(no error)");
    return wasmos_dlerror_code();
}

/* ------------------------------------- a data block on a window (#1054)
 *
 * dl_load takes the library's data block from the caller (memory_base), and
 * the kernel copies the library's data segments into it while it instantiates
 * the library, through the library instance's view of linear memory. A block
 * that overlaps a window (docs/architecture/12-dma-transfers.md) is refused
 * with WASMOS_ERR_DL_BAD_REQUEST: the copy would write a read-only window
 * through a read-only view, or a writable one over the lender's bytes.
 *
 * `dlopen_probe window ro <ep>` asks `native_probe ro-owner` at endpoint <ep>
 * for a borrow and maps it READ; `dlopen_probe window own` maps a buffer of
 * its own. Either way it offers the window as libdla.wlp's data block, then
 * checks the window kept its bytes and libdla still loads by dlopen. One line:
 *   [dl-win] <case>: refused <0|1> rc <code> intact <0|1> compute <n>
 * refused 1 when dl_load answered WASMOS_ERR_DL_BAD_REQUEST, intact 1 when the
 * window holds what its owner wrote, compute 44 as in the main run.
 * Regression: #1054 */

/* The protocol of native_probe's ro-owner: HELLO asks it for a borrow, MAP
 * answers with the borrow id in arg0. */
#define WIN_MSG_HELLO 0x7F10
#define WIN_MSG_MAP 0x7F11
/* native_probe's RO_BYTES and RO_FILL: the owner's buffer is RO_FILL up to a
 * final NUL. */
#define WIN_BYTES (14 * 4096)
#define WIN_FILL 0xE5u
#define WIN_LIBDLA "/boot/examples/libdla.wlp"

/* The package at `path` in a new transfer buffer this process owns; the
 * buffer id with *out_size set, or a negative code. */
static int32_t win_read_package(const char* path, uint32_t* out_size) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size == 0u) {
        return WASMOS_ERR_DL_NOT_FOUND;
    }
    uint8_t* bytes = (uint8_t*)malloc(st.st_size);
    int fd = bytes ? open(path, O_RDONLY) : -1;
    int32_t bid = WASMOS_NOMEM;
    if (fd >= 0) {
        uint32_t done = 0;
        ssize_t got = 1;
        while (done < st.st_size && got > 0) {
            got = read(fd, bytes + done, st.st_size - done);
            done += got > 0 ? (uint32_t)got : 0u;
        }
        (void)close(fd);
        bid = done == st.st_size ? wasmos_xfer_buffer_acquire((int32_t)done) : WASMOS_ERR_FS_IO;
        if (bid > 0 && wasmos_xfer_buffer_write(bid, bytes, (int32_t)done, 0) != 0) {
            (void)wasmos_xfer_buffer_release(bid);
            bid = WASMOS_ERR_FS_BUFFER;
        }
    }
    free(bytes);
    *out_size = (uint32_t)st.st_size;
    return bid;
}

/* A window: a borrow from the owner at `owner_ep`, mapped READ, when
 * `owner_ep` > 0, else a buffer of this process's own, mapped and filled with
 * WIN_FILL up to a final NUL. Its offset, or a negative code. */
static int32_t win_map(int32_t owner_ep) {
    if (owner_ep <= 0) {
        int32_t own = wasmos_xfer_buffer_acquire(WIN_BYTES);
        int32_t off = own > 0 ? wasmos_xfer_buffer_map(own) : own;
        if (off >= 0) {
            memset((void*)(uintptr_t)off, (int)WIN_FILL, WIN_BYTES - 1);
            ((uint8_t*)(uintptr_t)off)[WIN_BYTES - 1] = 0;
        }
        return off;
    }
    int32_t ep = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t m;
    if (ep < 0 || wasmos_ipc_send(owner_ep, ep, WIN_MSG_HELLO, 0, 0, 0, 0, 0) != 0 ||
        wasmos_ipc_recv_message(ep, &m) != 1 || m.type != WIN_MSG_MAP) {
        return WASMOS_ERR_DL_BAD_REQUEST;
    }
    return wasmos_xfer_buffer_map_borrow(m.arg0, WASMOS_BUFFER_GRANT_READ);
}

static int run_window(const char* which, int32_t owner_ep) {
    /* libdla needs libdlb: loaded first, so dl_load asks libdla only for its
     * data block. */
    void* dlb = dlopen("/boot/examples/libdlb.wlp", RTLD_NOW);
    uint32_t size = 0;
    int32_t bid = dlb ? win_read_package(WIN_LIBDLA, &size) : WASMOS_ERR_DL_NOT_FOUND;
    int32_t off = bid > 0 ? win_map(owner_ep) : bid;
    if (off < 0) {
        printf("[dl-win] %s: no window rc %d\n", which, (int)off);
        return 1;
    }
    wasmos_dl_load_t req;
    memset(&req, 0, sizeof(req));
    req.version = WASMOS_DL_LOAD_VERSION;
    memcpy(req.soname, "libdla.wlp", 10u);
    req.soname_len = 10u;
    int32_t rc = wasmos_dl_load(bid, (int32_t)size, &req);
    if (rc != 0 || req.status != WASMOS_DL_NEED_MEMORY || req.memory_align == 0u) {
        printf("[dl-win] %s: no memory request rc %d status %u\n",
               which,
               (int)rc,
               (unsigned)req.status);
        return 1;
    }
    req.memory_base = ((uint32_t)off + req.memory_align - 1u) & ~(req.memory_align - 1u);
    req.status = WASMOS_DL_LOADED;
    printf("[dl-win] %s: offering the window\n", which);
    rc = wasmos_dl_load(bid, (int32_t)size, &req);
    (void)wasmos_xfer_buffer_release(bid);
    const uint8_t* window = (const uint8_t*)(uintptr_t)off;
    int intact = window[WIN_BYTES - 1] == 0;
    for (uint32_t i = 0; i + 1u < WIN_BYTES && intact; ++i) {
        intact = window[i] == WIN_FILL;
    }
    void* dla = dlopen(WIN_LIBDLA, RTLD_NOW);
    int (*compute)(int) = dla ? (int (*)(int))dlsym(dla, "dla_compute") : NULL;
    printf("[dl-win] %s: refused %d rc %d intact %d compute %d\n",
           which,
           rc == WASMOS_ERR_DL_BAD_REQUEST,
           (int)rc,
           intact,
           compute ? compute(1) : -1);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 2 && strcmp(argv[1], "window") == 0) {
        return run_window(argv[2], argc > 3 ? (int32_t)strtol(argv[3], NULL, 10) : 0);
    }
    void* dla = dlopen("/boot/examples/libdla.wlp", RTLD_NOW);
    if (!dla) {
        failure("dlopen libdla.wlp");
        return 1;
    }
    int (*compute)(int) = (int (*)(int))dlsym(dla, "dla_compute");
    int (*apply)(int (*)(int), int) = (int (*)(int (*)(int), int))dlsym(dla, "dla_apply");
    const char* (*name)(int) = (const char* (*)(int))dlsym(dla, "dla_name");
    int* calls = (int*)dlsym(dla, "dla_calls");
    if (!compute || !apply || !name || !calls) {
        failure("dlsym libdla.wlp");
        return 1;
    }
    /* 2 * (2 * 10 + 1 + 1): libdlb's constructor before libdla's. */
    int computed = compute(1);
    printf("dlopen_probe: compute %d apply %d data %s counter %d\n",
           computed,
           apply(add_one, 41),
           name(2),
           *calls);

    /* The same handle by name, without a search; a symbol of a library it
     * needs through its handle; one of the main module through RTLD_DEFAULT. */
    void* again = dlopen("libdla.wlp", RTLD_NOW);
    int (*twice)(int) = (int (*)(int))dlsym(dla, "dlb_twice");
    int (*scale)(int) = (int (*)(int))dlsym(RTLD_DEFAULT, "dlopen_probe_scale");
    printf("dlopen_probe: again %d needed %d default %d close %d\n",
           again == dla,
           twice ? twice(5) : -1,
           scale ? scale(4) : -1,
           dlclose(again));

    int missing =
        dlopen("libdlnone.wlp", RTLD_NOW) == NULL && failure("missing") == WASMOS_ERR_DL_NOT_FOUND;
    int not_library = dlopen("/boot/examples/dlopen_probe.wap", RTLD_NOW) == NULL &&
                      failure("not a library") == WASMOS_ERR_DL_NOT_LIBRARY;
    int unresolved =
        dlopen("libdlc.wlp", RTLD_NOW) == NULL && failure("unresolved") == WASMOS_ERR_DL_UNRESOLVED;
    int no_symbol =
        dlsym(dla, "dla_nothing") == NULL && failure("no symbol") == WASMOS_ERR_DL_UNRESOLVED;
    /* The kernel copies a name it looks up: one past the limit is refused
     * before the copy. */
    uint32_t value = 0;
    memset(g_long_name, 'x', sizeof(g_long_name));
    int long_name =
        wasmos_dl_sym((int32_t)(uintptr_t)dla, g_long_name, (int32_t)sizeof(g_long_name), &value) ==
        WASMOS_ERR_DL_BAD_REQUEST;
    /* The library still works after the failures; dlerror reports each
     * failure once. */
    printf("dlopen_probe: failures %d %d %d %d %d after %d cleared %d\n",
           missing,
           not_library,
           unresolved,
           no_symbol,
           long_name,
           compute(2),
           dlerror() == NULL);
    return 0;
}
