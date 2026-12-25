/* nbridge.c - the bridge runtime of a native payload: fibers and the switch
 * into and out of them (wasmos/nbridge.h). The library heap is
 * nbridge_heap.c. */
#include "wasmos/nbridge.h"

#include "nbridge_internal.h"

#include "wasmos_status.h"

/* The saved context wasmos_nbridge_switch leaves below a stack pointer
 * (nbridge_switch_<arch>.S), and where in it the return address and the
 * floating-point control state lie. */
#if defined(__x86_64__)
#define WASMOS_NBRIDGE_FRAME_BYTES 64u
#define WASMOS_NBRIDGE_FRAME_RETURN 56u
/* The first frame ends 8 bytes below the stack's end: `ret` pops the return
 * address and leaves the stack pointer 8 below a 16-byte boundary, as a call
 * does (System V AMD64 ABI 3.2.2). */
#define WASMOS_NBRIDGE_FRAME_TOP_GAP 8u
#elif defined(__aarch64__)
#define WASMOS_NBRIDGE_FRAME_BYTES 176u
#define WASMOS_NBRIDGE_FRAME_RETURN 88u
#define WASMOS_NBRIDGE_FRAME_TOP_GAP 0u
#else
#error "the native bridge runtime has no fiber switch for this architecture"
#endif

void wasmos_nbridge_switch(void** save_sp, void* load_sp);

/* The descriptor the library's generated code defines; the loader writes its
 * fiber_base before any call (wasmos_native_lib.h). */
extern wasmos_nlib_descriptor_t wasmos_nlib_descriptor;

enum { FIBER_FREE = 0, FIBER_RUNNING, FIBER_SUSPENDED, FIBER_DONE };

/* One fiber. `sp` is its saved stack pointer while it is suspended, `caller`
 * the saved stack pointer of the WARP stack while it runs. `value` is the
 * body's result once it is done, and the callback's result when it is
 * resumed. */
typedef struct {
    void* sp;
    void* caller;
    wasmos_nbridge_body_t body;
    uint64_t args[WASMOS_NBRIDGE_MAX_ARGS];
    uint64_t value;
    uint64_t callback_args[WASMOS_NLIB_CALLBACK_ARGS];
    uint32_t callback;
    uint32_t state;
} fiber_t;

static fiber_t g_fibers[WASMOS_NLIB_MAX_FIBERS];
/* The fiber whose stack is executing; NULL on the WARP stack. */
static fiber_t* g_running;
/* The facade's linear-memory base: one value for the life of the process,
 * recorded at every call. */
static uint8_t* g_linmem;

/* Where a new fiber starts: runs the body, then leaves the fiber for good. */
static void fiber_main(void) {
    fiber_t* f = g_running;
    f->value = f->body(f->args);
    f->state = FIBER_DONE;
    wasmos_nbridge_switch(&f->sp, f->caller);
    __builtin_trap(); /* a finished fiber is never switched to */
}

/* The end of fiber `index`'s stack (wasmos_nlib_descriptor_t.fiber_base). */
static uint8_t* fiber_top(uint32_t index) {
    uint64_t slot = (uint64_t)wasmos_nlib_descriptor.fiber_stack_bytes + 4096u;
    return (uint8_t*)(uintptr_t)(wasmos_nlib_descriptor.fiber_base + (index + 1u) * slot);
}

/* Switches into `f` until it finishes or suspends, then fills the reply. */
static int32_t fiber_run(fiber_t* f, uint8_t* linmem, uint32_t reply_offset) {
    wasmos_nlib_reply_t* reply = (wasmos_nlib_reply_t*)(void*)(linmem + reply_offset);
    g_linmem = linmem;
    g_running = f;
    f->state = FIBER_RUNNING;
    wasmos_nbridge_switch(&f->caller, f->sp);
    g_running = 0;
    if (f->state == FIBER_DONE) {
        reply->value = f->value;
        f->state = FIBER_FREE;
        return WASMOS_NLIB_DONE;
    }
    reply->value = 0;
    reply->fiber = (uint32_t)(f - g_fibers) + 1u;
    reply->callback = f->callback;
    for (uint32_t i = 0; i < WASMOS_NLIB_CALLBACK_ARGS; ++i) {
        reply->args[i] = f->callback_args[i];
    }
    return WASMOS_NLIB_CALLBACK;
}

int wasmos_nbridge_range_ok(uint32_t offset, uint64_t len) {
    return len <= WASMOS_NLIB_LINMEM_LIMIT && offset <= WASMOS_NLIB_LINMEM_LIMIT - len;
}

int32_t wasmos_nbridge_enter(wasmos_nbridge_body_t body, const uint64_t* args, uint32_t nargs,
                             uint8_t* linmem, uint32_t reply) {
    if (!wasmos_nbridge_range_ok(reply, sizeof(wasmos_nlib_reply_t)) ||
        nargs > WASMOS_NBRIDGE_MAX_ARGS) {
        return WASMOS_ERR_NLIB_BAD_POINTER;
    }
    uint32_t count = wasmos_nlib_descriptor.fiber_count;
    fiber_t* f = 0;
    for (uint32_t i = 0; i < count && i < WASMOS_NLIB_MAX_FIBERS; ++i) {
        if (g_fibers[i].state == FIBER_FREE) {
            f = &g_fibers[i];
            break;
        }
    }
    if (!f) {
        return WASMOS_ERR_NLIB_NO_FIBER;
    }
    f->body = body;
    for (uint32_t i = 0; i < nargs; ++i) {
        f->args[i] = args[i];
    }
    /* A first context whose restore enters fiber_main. */
    uint64_t* frame = (uint64_t*)(void*)(fiber_top((uint32_t)(f - g_fibers)) -
                                         WASMOS_NBRIDGE_FRAME_TOP_GAP - WASMOS_NBRIDGE_FRAME_BYTES);
    for (uint32_t i = 0; i < WASMOS_NBRIDGE_FRAME_BYTES / 8u; ++i) {
        frame[i] = 0;
    }
#if defined(__x86_64__)
    /* MXCSR 0x1F80 and x87 control word 0x037F: the ABI's values at process
     * start (System V AMD64 ABI 3.4.1). */
    frame[0] = 0x1F80u | ((uint64_t)0x037Fu << 32);
#endif
    frame[WASMOS_NBRIDGE_FRAME_RETURN / 8u] = (uint64_t)(uintptr_t)fiber_main;
    f->sp = frame;
    return fiber_run(f, linmem, reply);
}

/* The fiber `id` names when it is suspended in a callback, else NULL. */
static fiber_t* fiber_suspended(uint32_t id) {
    if (id == 0u || id > WASMOS_NLIB_MAX_FIBERS || id > wasmos_nlib_descriptor.fiber_count ||
        g_fibers[id - 1u].state != FIBER_SUSPENDED) {
        return 0;
    }
    return &g_fibers[id - 1u];
}

int32_t wasmos_nbridge_resume(uint32_t fiber, uint64_t value, uint8_t* linmem, uint32_t reply) {
    fiber_t* f = fiber_suspended(fiber);
    if (!f) {
        return WASMOS_ERR_NLIB_BAD_FIBER;
    }
    if (!wasmos_nbridge_range_ok(reply, sizeof(wasmos_nlib_reply_t))) {
        return WASMOS_ERR_NLIB_BAD_POINTER;
    }
    f->value = value;
    return fiber_run(f, linmem, reply);
}

int32_t wasmos_nbridge_abandon(uint32_t fiber) {
    fiber_t* f = fiber_suspended(fiber);
    if (!f) {
        return WASMOS_ERR_NLIB_BAD_FIBER;
    }
    f->state = FIBER_FREE;
    return 0;
}

void wasmos_nbridge_resume_v2(const uint8_t* params, uint8_t* results, void* ctx) {
    uint32_t fiber = *(const uint32_t*)(const void*)params;
    uint64_t value = *(const uint64_t*)(const void*)(params + 8u);
    uint32_t reply = *(const uint32_t*)(const void*)(params + 16u);
    *(int32_t*)(void*)results = wasmos_nbridge_resume(fiber, value, (uint8_t*)ctx, reply);
}

void wasmos_nbridge_abandon_v2(const uint8_t* params, uint8_t* results, void* ctx) {
    (void)ctx;
    *(int32_t*)(void*)results = wasmos_nbridge_abandon(*(const uint32_t*)(const void*)params);
}

uint64_t wasmos_nbridge_callback(uint32_t callback, const uint64_t* args, uint32_t nargs) {
    fiber_t* f = g_running;
    f->callback = callback;
    for (uint32_t i = 0; i < WASMOS_NLIB_CALLBACK_ARGS; ++i) {
        f->callback_args[i] = i < nargs ? args[i] : 0u;
    }
    f->state = FIBER_SUSPENDED;
    wasmos_nbridge_switch(&f->sp, f->caller);
    return f->value;
}

void* wasmos_nbridge_ptr(uint32_t offset) {
    return offset ? g_linmem + offset : 0;
}

uint32_t wasmos_nbridge_offset(const void* ptr) {
    return ptr ? (uint32_t)((const uint8_t*)ptr - g_linmem) : 0u;
}

uint8_t* wasmos_nbridge_linmem(void) {
    return g_linmem;
}

int wasmos_nbridge_on_fiber(void) {
    return g_running != 0;
}
