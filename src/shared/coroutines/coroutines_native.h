/* coroutines_native.h - the native runtime's glue for the shared coroutine
 * core (coroutines_core.c built with WASMOS_COROUTINES_RUNTIME_NATIVE, and
 * coroutines_native.c). Internal to src/shared/coroutines: it maps the core's
 * record types and states onto the public native records
 * (wasmos/coroutine_native.h), whose layouts the Zig binding and the
 * context-switch assembly fix. */
#ifndef WASMOS_COROUTINES_NATIVE_H
#define WASMOS_COROUTINES_NATIVE_H

#include "wasmos/coroutine_native.h"

#if (!defined(__x86_64__) && !defined(__aarch64__)) || defined(__wasm__)
#error "native coroutines require x86_64 or aarch64 native code"
#endif

typedef wasmos_native_coroutine_runtime_t coroutines_runtime_t;
typedef wasmos_native_coroutine_t coroutines_coroutine_t;

enum {
    COROUTINES_NEW = WASMOS_NATIVE_COROUTINE_NEW,
    COROUTINES_READY = WASMOS_NATIVE_COROUTINE_READY,
    COROUTINES_RUNNING = WASMOS_NATIVE_COROUTINE_RUNNING,
    COROUTINES_WAITING = WASMOS_NATIVE_COROUTINE_WAITING,
    COROUTINES_DEAD = WASMOS_NATIVE_COROUTINE_DEAD,
};

#include "coroutines_core.h"

#endif /* WASMOS_COROUTINES_NATIVE_H */
