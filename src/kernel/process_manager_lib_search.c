/* process_manager_lib_search.c -- the directories a link set's library search
 * tries, in order (docs/architecture/41-dynamic-libraries.md, "Naming and
 * Search"; docs/architecture/42-system-volumes-and-search-paths.md, "LIB_PATH
 * and Doc 41"). pm_link_read_next (process_manager_spawn.c) walks them for each
 * NEEDED name; libc's dlopen keeps the same list (k_dl_dirs,
 * src/libc/src/dlfcn.c). */

#include "process_manager_internal.h"

#include <string.h>

#ifndef WASMOS_EXAMPLES_VOLUME
#error "WASMOS_EXAMPLES_VOLUME is a -D of the kernel profile (scripts/buildgen/toolchains.py)"
#endif

/* The fixed search directories, before the requester's own. The system's is
 * first, so no later directory can replace a system library of the same
 * soname. /examples/lib, in a configuration that builds the examples volume,
 * follows /user/lib.
 * TODO(#1262): LIB_PATH from the spawn environment replaces the entries after
 * the system directory, with /examples/lib in its default; until then the
 * examples volume's directory is compiled in. */
static const char* const k_pm_lib_dirs[] = {
    "/wasmos/system/lib",
    "/user/lib",
#if WASMOS_EXAMPLES_VOLUME
    "/examples/lib",
#endif
};

#define PM_LIB_FIXED_DIRS ((uint32_t)(sizeof(k_pm_lib_dirs) / sizeof(k_pm_lib_dirs[0])))

int pm_lib_search_dir(uint32_t step, const char* own, uint32_t own_len, const char** dir,
                      uint32_t* dir_len) {
    if (step < PM_LIB_FIXED_DIRS) {
        *dir = k_pm_lib_dirs[step];
        *dir_len = (uint32_t)strlen(k_pm_lib_dirs[step]);
        return 1;
    }
    if (step > PM_LIB_FIXED_DIRS) {
        return -1;
    }
    if (!own) {
        return 0;
    }
    *dir = own;
    *dir_len = own_len;
    return 1;
}
