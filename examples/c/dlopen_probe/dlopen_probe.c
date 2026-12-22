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
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"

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

int main(void) {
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
