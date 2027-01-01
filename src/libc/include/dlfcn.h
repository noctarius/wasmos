#ifndef WASMOS_LIBC_DLFCN_H
#define WASMOS_LIBC_DLFCN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * dlfcn.h — loading a library into the running program
 * (docs/architecture/41-dynamic-libraries.md, "dlopen"), on the WARP runtime,
 * for a program that is a link set: a position-independent main module
 * (`wasmos-clang -pie`) or one whose manifest names libraries.
 *
 * Every library is bound when it loads and stays loaded: the mode flags are
 * accepted for portability and change nothing, and dlclose drops only the
 * handle. A library's symbols join the scope later loads resolve against.
 */

#define RTLD_LAZY 0x1
#define RTLD_NOW 0x2
#define RTLD_GLOBAL 0x100
#define RTLD_LOCAL 0

/* The handle of the main module: dlsym on it searches every module. */
#define RTLD_DEFAULT ((void*)(uintptr_t)1u)

/* Loads the library `file` and the libraries it needs, runs their
 * relocations and constructors, dependencies first, and returns its handle;
 * the same handle for a library already loaded under the same name. A `file`
 * containing '/' is a path; any other is a library name (its soname), looked
 * for in /wasmos/system/lib, then /user/lib, then, in a system with the
 * examples volume, /examples/lib. A NULL `file` returns
 * RTLD_DEFAULT. Returns NULL on failure, with the reason for dlerror. */
void* dlopen(const char* file, int mode);

/* The address of `symbol` in the library `handle` or a library it needs, or
 * in any module for RTLD_DEFAULT: a function's function pointer, or a data
 * symbol's address. NULL when there is none, with the reason for dlerror. */
void* dlsym(void* handle, const char* symbol);

/* The reason for the last dlopen or dlsym failure as a string, or NULL when
 * nothing failed since the last call. The string lives until the next call
 * into this header. */
char* dlerror(void);

/* Drops `handle`. The library stays loaded (doc 41: no unloading). Returns
 * 0. */
int dlclose(void* handle);

/* The packed code (abi/errors.yaml) of the last dlopen or dlsym failure, 0
 * when the last one succeeded. */
int32_t wasmos_dlerror_code(void);

#ifdef __cplusplus
}
#endif

#endif
