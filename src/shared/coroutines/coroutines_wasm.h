/* coroutines_wasm.h - the WASM runtime's glue for the shared coroutine core
 * (coroutines_core.c built with WASMOS_COROUTINES_RUNTIME_WASM, and
 * coroutines_wasm.c). Internal to src/shared/coroutines: it maps the core's
 * record types and states onto the public WASM records
 * (wasmos/coroutine_wasm.h), whose layouts the language bindings fix. */
#ifndef WASMOS_COROUTINES_WASM_H
#define WASMOS_COROUTINES_WASM_H

#include "wasmos/coroutine_wasm.h"

typedef wasmos_wasm_runtime_t coroutines_runtime_t;
typedef wasmos_wasm_coroutine_t coroutines_coroutine_t;

enum {
    COROUTINES_NEW = WASMOS_WASM_COROUTINE_NEW,
    COROUTINES_READY = WASMOS_WASM_COROUTINE_READY,
    COROUTINES_RUNNING = WASMOS_WASM_COROUTINE_RUNNING,
    COROUTINES_WAITING = WASMOS_WASM_COROUTINE_WAITING,
    COROUTINES_DEAD = WASMOS_WASM_COROUTINE_DEAD,
};

#include "coroutines_core.h"

#endif /* WASMOS_COROUTINES_WASM_H */
