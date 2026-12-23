/* nbridge.c - the bridge runtime of a native payload: fibers, the switch into
 * and out of them, and the library heap (wasmos/nbridge.h). */
#include "wasmos/nbridge.h"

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

/* The heap: free blocks in one list in address order, neighbours merged
 * (K&R, 8.7). A block starts with its header; `size` counts the header.
 *
 * Headers lie in the facade's linear memory, which every wasm module of the
 * process can write, so the heap trusts none of them: every block it reads a
 * header of, links to, frees or hands out lies whole inside the linear memory
 * native code may address (WASMOS_NLIB_LINMEM_LIMIT), or the process ends.
 * Rewritten headers can then only misplace blocks inside linear memory, which
 * wasm code can write anyway; they never steer a native write outside it. */
typedef struct heap_block {
    struct heap_block* next;
    uint64_t size;
} heap_block_t;

#define HEAP_ALIGN 16ull
#define HEAP_ARENA_BYTES 0x10000u

static heap_block_t* g_heap_free;

/* Ends the process unless `b` is a block wholly inside the linear memory
 * native code may address: 16-byte aligned, past offset 0, at least a header
 * and one aligned unit long. */
static heap_block_t* heap_checked(heap_block_t* b) {
    uint64_t at = (uint64_t)((uint8_t*)b - g_linmem);
    if ((uint8_t*)b < g_linmem + HEAP_ALIGN || (at & (HEAP_ALIGN - 1u)) != 0u ||
        at > WASMOS_NLIB_LINMEM_LIMIT) {
        __builtin_trap();
    }
    uint64_t size = b->size;
    if (size < 2u * HEAP_ALIGN || (size & (HEAP_ALIGN - 1u)) != 0u ||
        size > WASMOS_NLIB_LINMEM_LIMIT - at) {
        __builtin_trap();
    }
    return b;
}

/* The block after `b` in the free list, checked, or NULL; a link must point
 * past the end of `b`, so the list cannot loop. */
static heap_block_t* heap_next(heap_block_t* b) {
    heap_block_t* n = b->next;
    if (!n) {
        return 0;
    }
    if (n < b || (uint8_t*)n - (uint8_t*)b < (int64_t)b->size) {
        __builtin_trap();
    }
    return heap_checked(n);
}

static void heap_insert(heap_block_t* b) {
    heap_block_t** link = &g_heap_free;
    heap_block_t* prev = 0;
    heap_checked(b);
    heap_block_t* cur = g_heap_free ? heap_checked(g_heap_free) : 0;
    while (cur && cur < b) {
        prev = cur;
        link = &cur->next;
        cur = heap_next(cur);
    }
    /* A block overlapping a free neighbour is freed twice or forged. */
    if ((prev && (uint8_t*)prev + prev->size > (uint8_t*)b) ||
        (cur && (uint8_t*)b + b->size > (uint8_t*)cur)) {
        __builtin_trap();
    }
    b->next = cur;
    *link = b;
    if (b->next && (uint8_t*)b + b->size == (uint8_t*)b->next) {
        b->size += b->next->size;
        b->next = b->next->next;
    }
    if (prev && (uint8_t*)prev + prev->size == (uint8_t*)b) {
        prev->size += b->size;
        prev->next = b->next;
    }
}

/* First fit; the rest of a larger block stays free when it can hold a block. */
static void* heap_take(uint64_t need) {
    heap_block_t** link = &g_heap_free;
    for (heap_block_t* b = g_heap_free ? heap_checked(g_heap_free) : 0; b;
         link = &b->next, b = heap_next(b)) {
        if (b->size < need) {
            continue;
        }
        if (b->size - need >= 2u * HEAP_ALIGN) {
            heap_block_t* rest = (heap_block_t*)(void*)((uint8_t*)b + need);
            rest->size = b->size - need;
            rest->next = b->next;
            *link = rest;
            b->size = need;
        } else {
            *link = b->next;
        }
        b->next = 0;
        return b + 1;
    }
    return 0;
}

void* wasmos_nbridge_malloc(size_t size) {
    if (size > WASMOS_NLIB_LINMEM_LIMIT) {
        return 0;
    }
    uint64_t need =
        (((uint64_t)size + HEAP_ALIGN - 1u) & ~(uint64_t)(HEAP_ALIGN - 1u)) + sizeof(heap_block_t);
    void* p = heap_take(need);
    if (p || !g_running) {
        return p;
    }
    uint64_t want = need + HEAP_ALIGN > HEAP_ARENA_BYTES ? need + HEAP_ALIGN : HEAP_ARENA_BYTES;
    uint64_t arena = wasmos_nbridge_callback(WASMOS_NLIB_CB_ARENA, &want, 1u);
    uint32_t offset = (uint32_t)arena;
    uint64_t bytes = arena >> 32;
    if (offset == 0u || !wasmos_nbridge_range_ok(offset, bytes)) {
        return 0;
    }
    /* A block the facade's allocator aligned for wasm, brought to HEAP_ALIGN. */
    uint32_t skew = (HEAP_ALIGN - (offset & (HEAP_ALIGN - 1u))) & (HEAP_ALIGN - 1u);
    if (bytes < skew + need) {
        return 0;
    }
    heap_block_t* b = (heap_block_t*)(void*)(g_linmem + offset + skew);
    b->size = (bytes - skew) & ~(uint64_t)(HEAP_ALIGN - 1u);
    heap_insert(b);
    return heap_take(need);
}

void* wasmos_nbridge_calloc(size_t count, size_t size) {
    if (size != 0u && count > WASMOS_NLIB_LINMEM_LIMIT / size) {
        return 0;
    }
    uint8_t* p = wasmos_nbridge_malloc(count * size);
    for (size_t i = 0; p && i < count * size; ++i) {
        p[i] = 0;
    }
    return p;
}

void wasmos_nbridge_free(void* ptr) {
    if (ptr) {
        heap_insert((heap_block_t*)ptr - 1);
    }
}
