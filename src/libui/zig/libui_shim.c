/* libui_shim.c
 * Freestanding WASM C shim for libui.
 *
 * Compiled by Zig's built-in Clang for wasm32-freestanding alongside the Zig
 * root source.  Provides:
 *   1. malloc/free/realloc/calloc: a first-fit free list over one static
 *      arena (ARENA_SIZE), the app's whole heap.
 *   2. The freestanding string/memory primitives libui (src/libui/src, compiled
 *      alongside this shim) and its headers reference (mem*, str*, strtol).
 *   3. libui_zig_* wrappers that expose libui as plain C functions with
 *      opaque context pointers so libui.zig needs no translated header.
 *
 * Built with WASMOS_LIBUI_SHIM_LIBC_WLP, for a fixed-layout main module whose
 * link set loads libc.wlp (docs/architecture/41-dynamic-libraries.md), it
 * provides only 3: libc.wlp is the link set's one allocator and supplies the
 * string functions, and a malloc defined here would take every library's
 * allocations onto the arena.
 *
 * Include-path ordering requirement (enforced by scripts/sdk/wasmos-zig):
 *   -I src/libc/zig/compat   ← intercepts <stdlib.h> / <string.h>
 *   -I src/libui/include     ← wasmos/libui.h
 *   -I src/libc/include      ← wasmos/api.h, wasmos/ipc.h, …
 *   -I src/drivers/include   ← wasmos_driver_abi.h (pulled by wasmos/ipc.h)
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if !defined(WASMOS_LIBUI_SHIM_LIBC_WLP)

/* -------------------------------------------------------------------------
 * Heap allocator (malloc / free / realloc / calloc)
 *
 * A first-fit free list over one static arena of ARENA_SIZE bytes, the whole
 * malloc budget of the app. The arena is a contiguous sequence of blocks, each
 * an 8-byte header (payload size, in-use flag) followed by its payload, so the
 * next block always starts right after the current one's payload. free() marks
 * a block unused; adjacent unused blocks are merged by the first-fit walk, so
 * a run of freed neighbours serves a request larger than any one of them.
 * Exhaustion surfaces as a NULL from malloc, which libui reports as a failure
 * from whichever call needed the memory.
 * ------------------------------------------------------------------------- */

/* Total bytes available to the app through malloc, headers included. Sized for
 * one libui context, its component pool and its text run cache (the shim caps
 * that cache below the arena, LIBUI_SHIM_TEXT_CACHE_BYTES). */
#define ARENA_SIZE (192u * 1024u)

/* Per-block header: payload size, then a non-zero word while the block is in
 * use. Eight bytes keep every payload 8-byte aligned, which is the alignment
 * malloc promises. */
#define ARENA_HEADER_BYTES 8u

/* A free remainder smaller than this stays part of the block it was split from
 * rather than becoming a block of its own. */
#define ARENA_MIN_SPLIT (ARENA_HEADER_BYTES + 16u)

typedef struct {
    uint32_t size;
    uint32_t used;
} arena_header_t;

static uint8_t g_arena[ARENA_SIZE] __attribute__((aligned(8)));
static int g_arena_ready;

static arena_header_t* arena_header(uint32_t offset) {
    return (arena_header_t*)(void*)&g_arena[offset];
}

/* One free block spanning the whole arena. */
static void arena_init(void) {
    arena_header_t* h = arena_header(0);
    h->size = ARENA_SIZE - ARENA_HEADER_BYTES;
    h->used = 0;
    g_arena_ready = 1;
}

/* True when `payload` is a block this arena handed out and has not freed:
 * inside the arena, 8-aligned, and its header marked in use. A pointer that
 * fails this did not come from malloc here (or was freed) and its header is
 * not trusted.
 * TODO: a stray 8-aligned pointer into a live payload whose bytes happen to
 * look like an in-use header passes this check; only walking the block chain
 * would rule it out. */
static int arena_owns(const void* payload) {
    const uint8_t* p = (const uint8_t*)payload;
    size_t offset;

    if (!g_arena_ready || !p || p < g_arena + ARENA_HEADER_BYTES || p >= g_arena + ARENA_SIZE) {
        return 0;
    }
    offset = (size_t)(p - g_arena);
    if ((offset % ARENA_HEADER_BYTES) != 0) {
        return 0;
    }
    const arena_header_t* h = (const arena_header_t*)(const void*)(p - ARENA_HEADER_BYTES);
    return h->used != 0 && h->size <= ARENA_SIZE - offset;
}

#ifdef WASMOS_LIBUI_SHIM_TEST_SEAMS
/* Test seam: return the arena to a single free block, so each test case starts
 * from the same state whatever order the suite runs in. Not compiled into a
 * guest. */
void libui_shim_arena_reset(void) {
    arena_init();
}
#endif

/* Allocate `size` bytes, 8-byte aligned and zero-filled. Returns NULL for a
 * zero size and when no free block can hold the request.
 *
 * Differs from the real libc: alignment is fixed at 8 bytes rather than
 * suitable for any type, and the block is zero-filled where C leaves it
 * indeterminate. Code that relies on either property will not port back to a
 * full libc unchanged. */
void* malloc(size_t size) {
    if (!size || size > ARENA_SIZE)
        return 0;
    if (!g_arena_ready)
        arena_init();
    const uint32_t want = ((uint32_t)size + 7u) & ~7u;
    uint32_t offset = 0;
    while (offset < ARENA_SIZE) {
        arena_header_t* h = arena_header(offset);
        if (!h->used) {
            /* Absorb the free blocks that follow before testing the fit. */
            uint32_t next = offset + ARENA_HEADER_BYTES + h->size;
            while (next < ARENA_SIZE && !arena_header(next)->used) {
                h->size += ARENA_HEADER_BYTES + arena_header(next)->size;
                next = offset + ARENA_HEADER_BYTES + h->size;
            }
            if (h->size >= want) {
                if (h->size - want >= ARENA_MIN_SPLIT) {
                    arena_header_t* rest = arena_header(offset + ARENA_HEADER_BYTES + want);
                    rest->size = h->size - want - ARENA_HEADER_BYTES;
                    rest->used = 0;
                    h->size = want;
                }
                h->used = 1;
                uint8_t* p = &g_arena[offset + ARENA_HEADER_BYTES];
                /* calloc-style zero-init so libui structs start clean */
                for (uint32_t i = 0; i < h->size; i++)
                    p[i] = 0;
                return p;
            }
        }
        offset += ARENA_HEADER_BYTES + h->size;
    }
    return 0;
}

/* Return a block to the arena. NULL, a pointer this allocator did not hand
 * out, and a block already freed are ignored, so callers can pair every malloc
 * with a free without further checks. */
void free(void* ptr) {
    if (!arena_owns(ptr))
        return;
    arena_header_t* h = (arena_header_t*)(void*)((uint8_t*)ptr - ARENA_HEADER_BYTES);
    h->used = 0;
}

/* Allocate n * size zeroed bytes, or NULL when that product overflows -- a
 * wrapped product would otherwise hand back a block smaller than the caller
 * asked for, which it then writes past. */
void* calloc(size_t n, size_t size) {
    if (n && size > (size_t)-1 / n) {
        return 0;
    }
    return malloc(n * size); /* malloc already zeroes */
}

/* Allocate a new `size`-byte block, copy the old contents into it and free
 * the old one. Returns NULL when the arena cannot hold the new block, leaving
 * the old block untouched; a NULL `old` behaves as a plain malloc. Bytes beyond
 * the old contents keep malloc's zero fill.
 *
 * Weaker than the real libc in one way: `old` must be a live pointer this
 * allocator returned. A foreign block's length is unknown, so such a pointer
 * yields NULL rather than a guess. */
void* realloc(void* old, size_t size) {
    if (!old) {
        return malloc(size);
    }
    if (!arena_owns(old)) {
        return 0;
    }
    const uint32_t old_size =
        ((const arena_header_t*)(const void*)((const uint8_t*)old - ARENA_HEADER_BYTES))->size;
    void* n = malloc(size);
    if (!n)
        return 0;
    size_t copy = size < (size_t)old_size ? size : (size_t)old_size;
    uint8_t* dst = (uint8_t*)n;
    const uint8_t* src = (const uint8_t*)old;
    for (size_t i = 0; i < copy; i++)
        dst[i] = src[i];
    free(old);
    return n;
}

/* Decimal only: `base` is ignored and `end` is never written.
 *
 * Skips leading spaces and tabs (not the full isspace set), accepts one
 * optional sign, then consumes ASCII digits.  Weaker than the real libc in
 * several ways: no other radix, no `end` output, no errno, and no
 * overflow/underflow detection — a value too large for long wraps silently.  A
 * string with no digits yields 0, indistinguishable from a parsed "0". */
long int strtol(const char* s, char** end, int base) {
    (void)end;
    (void)base;
    long int v = 0;
    int neg = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
    }
    return neg ? -v : v;
}

#endif /* !WASMOS_LIBUI_SHIM_LIBC_WLP */

/* -------------------------------------------------------------------------
 * String primitives (no recursion risk — manual loops, no libc calls)
 *
 * These follow the standard signatures and return values.  Common to all of
 * them, and weaker than a real libc: no argument is null-checked, no size is
 * validated, and nothing detects a destination too small — the caller owes
 * every precondition the C standard states.  There are no restrict-based
 * assumptions either way; only memmove() handles overlap.
 *
 * Compiled for wasm32 only. A host build (tests/unit/test_libui_zig.zig) takes
 * them from the host libc; defining them there as well collides with the
 * copies Zig's compiler_rt exports for the host link.
 * ------------------------------------------------------------------------- */

#if defined(__wasm__) && !defined(WASMOS_LIBUI_SHIM_LIBC_WLP)

void* memset(void* s, int c, size_t n) {
    /* Word-optimized (8 bytes/store, 32-byte unrolled stride); no libc calls or
     * __builtin_memset, so no recursion risk and no bulk-memory dependency. */
    uint8_t* d = (uint8_t*)s;
    const uint8_t v8 = (uint8_t)c;
    uint64_t v64 = v8;
    v64 |= v64 << 8;
    v64 |= v64 << 16;
    v64 |= v64 << 32;
    while (n && ((uintptr_t)d & 7u)) {
        *d++ = v8;
        n--;
    }
    uint64_t* q = (uint64_t*)d;
    while (n >= 32) {
        q[0] = v64;
        q[1] = v64;
        q[2] = v64;
        q[3] = v64;
        q += 4;
        n -= 32;
    }
    while (n >= 8) {
        *q++ = v64;
        n -= 8;
    }
    d = (uint8_t*)q;
    while (n--) {
        *d++ = v8;
    }
    return s;
}

/* Byte-at-a-time forward copy, returning `dst`.  Overlapping regions are not
 * supported; use memmove() for those. */
void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; i++)
        d[i] = s[i];
    return dst;
}

/* Copy that tolerates overlap, choosing the direction from the pointer order,
 * and returns `dst`. */
void* memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++)
            d[i] = s[i];
    } else {
        for (size_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
    return dst;
}

/* Compare n bytes.  Returns 0 when equal, otherwise the difference of the first
 * differing bytes compared as unsigned char — the sign is meaningful, the
 * magnitude is not. */
int memcmp(const void* s1, const void* s2, size_t n) {
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (int)a[i] - (int)b[i];
    }
    return 0;
}

/* Address of the first byte equal to (unsigned char)c within the first n bytes,
 * or NULL when it does not occur.  All n bytes are read regardless of any NUL
 * among them. */
void* memchr(const void* s, int c, size_t n) {
    const uint8_t* p = (const uint8_t*)s;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == (uint8_t)c)
            return (void*)(p + i);
    }
    return 0;
}

/* Bytes before the terminating NUL, which must exist — there is no bound. */
size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* Copy `src` including its NUL and return `dst`.  Unbounded: `dst` must already
 * be large enough. */
char* strcpy(char* dst, const char* src) {
    char* r = dst;
    while ((*dst++ = *src++)) {
    }
    return r;
}

/* Copy at most n bytes and pad the remainder of `dst` with NULs, returning
 * `dst`.  Follows the standard's trap: a `src` of n bytes or longer leaves
 * `dst` without a terminator. */
char* strncpy(char* dst, const char* src, size_t n) {
    size_t i;
    for (i = 0; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

/* Compare two NUL-terminated strings; 0 when equal, otherwise the signed
 * difference of the first differing bytes taken as unsigned char. */
int strcmp(const char* s1, const char* s2) {
    while (*s1 && *s1 == *s2) {
        s1++;
        s2++;
    }
    return (unsigned char)*s1 - (unsigned char)*s2;
}

/* strcmp() restricted to the first n bytes, stopping early at a shared NUL. */
int strncmp(const char* s1, const char* s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i])
            return (unsigned char)s1[i] - (unsigned char)s2[i];
        if (!s1[i])
            return 0;
    }
    return 0;
}

/* Append `src` (with its NUL) after the existing contents of `dst` and return
 * `dst`.  Unbounded: `dst` must have room for both strings. */
char* strcat(char* dst, const char* src) {
    char* r = dst;
    while (*dst)
        dst++;
    while ((*dst++ = *src++)) {
    }
    return r;
}

/* Append at most n bytes of `src`, always NUL-terminating, and return `dst`.
 * `n` bounds the appended bytes only, so `dst` needs room for its current
 * contents plus n + 1 bytes. */
char* strncat(char* dst, const char* src, size_t n) {
    char* r = dst;
    while (*dst)
        dst++;
    for (size_t i = 0; i < n && src[i]; i++)
        *dst++ = src[i];
    *dst = 0;
    return r;
}

/* First occurrence of (unsigned char)c in `s`, or NULL.  Searching for 0
 * returns the terminator's address, as the standard requires. */
char* strchr(const char* s, int c) {
    for (; *s; s++)
        if ((unsigned char)*s == (unsigned char)c)
            return (char*)s;
    if (!c)
        return (char*)s;
    return 0;
}

/* Last occurrence of (unsigned char)c in `s`, or NULL.  Searching for 0 returns
 * the terminator's address. */
char* strrchr(const char* s, int c) {
    const char* last = 0;
    for (; *s; s++)
        if ((unsigned char)*s == (unsigned char)c)
            last = s;
    if (!c)
        return (char*)s;
    return (char*)last;
}

/* First occurrence of `needle` in `haystack`, or NULL.  An empty needle matches
 * at the start.  Naive O(n*m) scan — adequate for the short strings this shim
 * sees, not for bulk text. */
char* strstr(const char* haystack, const char* needle) {
    if (!*needle)
        return (char*)haystack;
    for (; *haystack; haystack++) {
        const char *h = haystack, *n = needle;
        while (*h && *n && *h == *n) {
            h++;
            n++;
        }
        if (!*n)
            return (char*)haystack;
    }
    return 0;
}

#endif /* __wasm__ && !WASMOS_LIBUI_SHIM_LIBC_WLP */

/* -------------------------------------------------------------------------
 * libui's declarations. wasmos/api.h hostcall declarations use
 * __attribute__((import_module,...)) which Clang for __wasm__ resolves to the
 * correct WASM import namespace.
 * ------------------------------------------------------------------------- */

/* The text run cache keeps its masks on this shim's heap; a quarter of the
 * arena leaves the rest to the context, its components and their strings. */
#if defined(WASMOS_LIBUI_SHIM_LIBC_WLP)
/* libc.wlp's heap grows with the module's memory: libui's own default
 * (UI_TEXT_CACHE_BYTES). */
#define LIBUI_SHIM_TEXT_CACHE_BYTES 0
#else
#define LIBUI_SHIM_TEXT_CACHE_BYTES ((int32_t)(ARENA_SIZE / 4u))
#endif

#include "wasmos/libui.h"

/* -------------------------------------------------------------------------
 * libui_zig_* wrappers
 * These are non-inline C functions that libui.zig calls via extern "C".
 * Using void* for the context avoids exposing the C struct layout to Zig.
 *
 * Every `void* ctx` here is a pointer from libui_zig_alloc_ctx() and is
 * dereferenced without a NULL check unless noted; the Zig Context type only
 * constructs one after a successful init, which is what upholds that.
 * ------------------------------------------------------------------------- */

/* Allocate a zeroed, uninitialised ui_context_t out of the arena.  Returns NULL
 * when the arena is exhausted.  The block is never freed — libui_zig_ui_destroy
 * releases the context's resources but the allocation itself is permanent. */
void* libui_zig_alloc_ctx(void) {
    return malloc(sizeof(ui_context_t));
}

/* Destroy the window and free everything the context owns, leaving it zeroed.
 * The ui_context_t allocation itself stays in the arena. */
void libui_zig_ui_destroy(void* ctx) {
    ui_destroy((ui_context_t*)ctx);
}

/* Set the window title, discarding the result — a title that is empty or longer
 * than 47 bytes is refused, and the caller cannot tell. */
void libui_zig_set_title(void* ctx, const char* title) {
    (void)ui_window_set_title((ui_context_t*)ctx, title);
}

/* Non-zero once the compositor has asked this window to close.  The flag is set
 * by event dispatch, so it only changes across a poll/drain call. */
int32_t libui_zig_close_requested(const void* ctx) {
    return ((const ui_context_t*)ctx)->close_requested;
}

/* Non-zero once the compositor or the font service the window depends on has
 * ended (ui_context_t.peer_gone); close_requested is set then too. */
int32_t libui_zig_peer_gone(const void* ctx) {
    return ((const ui_context_t*)ctx)->peer_gone;
}

/* Request a repaint on the next drain. */
void libui_zig_mark_dirty(void* ctx) {
    ui_mark_dirty((ui_context_t*)ctx);
}

/* The window's content size in pixels: the size it opened with, then the
 * size of the last surface a resize installed. The root panel spans it. */
int32_t libui_zig_width(const void* ctx) {
    return ((const ui_context_t*)ctx)->width;
}

int32_t libui_zig_height(const void* ctx) {
    return ((const ui_context_t*)ctx)->height;
}

/* Component id of the tree root, created by init: a PANEL with vertical
 * layout, sized to the window. */
int32_t libui_zig_root_id(const void* ctx) {
    return ((const ui_context_t*)ctx)->root_id;
}

/* Component creation.  Each returns the new component's id or -1 on failure,
 * and leaves it detached until libui_zig_append_child() links it in. */
int32_t libui_zig_create_panel(void* ctx) {
    return ui_component_create_panel((ui_context_t*)ctx);
}

int32_t libui_zig_create_label(void* ctx) {
    return ui_component_create_label((ui_context_t*)ctx);
}

int32_t libui_zig_create_button(void* ctx) {
    return ui_component_create_button((ui_context_t*)ctx);
}

/* A MENU_BAR outside a menu bar window is simply the toolkit's horizontal
 * container: children are placed left to right and their preferred_h is read as
 * a preferred WIDTH.  libui.zig exposes it under the name createRow. */
int32_t libui_zig_create_row(void* ctx) {
    return ui_component_create_row((ui_context_t*)ctx);
}

int32_t libui_zig_create_menu_bar(void* ctx) {
    return ui_component_create_menu_bar((ui_context_t*)ctx);
}

/* Component tree.  Appends `child_id` as the last child of `parent_id`,
 * discarding the result — an unknown id or a self-append leaves the tree
 * unchanged and is not reported. */
void libui_zig_append_child(void* ctx, int32_t parent_id, int32_t child_id) {
    (void)ui_component_append_child((ui_context_t*)ctx, parent_id, child_id);
}

/* Text.  Copies `text` into the component (LABEL, BUTTON, TEXT_INPUT, CHECKBOX,
 * DROPDOWN or MENU_ITEM); the caller keeps ownership of the string.  Does not
 * mark the context dirty, so a live update needs libui_zig_mark_dirty(). */
void libui_zig_set_text(void* ctx, int32_t id, const char* text) {
    ui_component_set_text((ui_context_t*)ctx, id, text);
}

/* Button action callback.  The signature matches ui_button_click_cb_t because
 * ui_context_t* and void* have identical representation in wasm32. */
typedef void (*libui_zig_cb_t)(void* ctx, int32_t id, void* user);

/* Install the click callback and mark the component clickable.  `user` is
 * stored as-is and handed back to the callback; it is neither copied nor freed,
 * so it must outlive the context.  The callback receives the context pointer as
 * its first argument. */
void libui_zig_set_button_action(void* ctx, int32_t id, libui_zig_cb_t cb, void* user) {
    ui_component_set_button_action((ui_context_t*)ctx, id, (ui_button_click_cb_t)cb, user);
}

/* Component property setters.  Each resolves `id` and does nothing when it is
 * unknown, and none of them marks the context dirty — call
 * libui_zig_mark_dirty() after changing a live component.  Colours are
 * 0xAARRGGBB. */
static ui_component_t* comp(void* ctx, int32_t id) {
    return ui_component_by_id((ui_context_t*)ctx, id);
}

void libui_zig_set_bg_color(void* ctx, int32_t id, uint32_t color) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->bg_color = color;
}

void libui_zig_set_fg_color(void* ctx, int32_t id, uint32_t color) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->fg_color = color;
}

void libui_zig_set_border_color(void* ctx, int32_t id, uint32_t color) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->border_color = color;
}

/* Preferred size along the parent's stacking axis: a height under a PANEL, a
 * WIDTH under a ROW or MENU_BAR.  Values of 8 or less are floored at 8 px by
 * the vertical layouts; a MENU_BAR reads 0 as "hidden". */
void libui_zig_set_preferred_h(void* ctx, int32_t id, int32_t h) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->preferred_h = h;
}

void libui_zig_set_padding_px(void* ctx, int32_t id, int32_t px) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->padding_px = px;
}

void libui_zig_set_gap_px(void* ctx, int32_t id, int32_t px) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->gap_px = px;
}

void libui_zig_set_border_px(void* ctx, int32_t id, int32_t px) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->border_px = px;
}

/* Non-zero makes the component answer click hit-tests.  Setting it without a
 * callback still consumes the click (drawing the pressed state) instead of
 * letting it fall through to whatever is behind. */
void libui_zig_set_clickable(void* ctx, int32_t id, int32_t val) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->clickable = val;
}

/* Event-driven lifecycle (ui_open + on_ready, ui_run, ui_pump) and the window's
 * loop. The callback types are libui's own; libui.zig declares the context
 * argument as an opaque pointer, which has the same representation. */

/* ui_open: start opening a `w` x `h` window and return at once. `on_ready`
 * (may be NULL) runs from the loop once with the open's status. Returns 0, or
 * -1 when the context could not be set up (on_ready then never runs). The
 * context's text run cache is capped at LIBUI_SHIM_TEXT_CACHE_BYTES. */
int32_t libui_zig_open(void* ctx, int32_t proc_ep, int32_t w, int32_t h, ui_ready_cb_t on_ready,
                       void* user) {
    int32_t rc = ui_open((ui_context_t*)ctx, proc_ep, w, h, on_ready, user);
    if (rc == 0)
        ui_set_text_cache_budget((ui_context_t*)ctx, LIBUI_SHIM_TEXT_CACHE_BYTES);
    return rc;
}

/* ui_run: run the window until it closes. 0 after a close, WASMOS_PEER_GONE
 * when the compositor or the font service ended, otherwise ui_loop_drain()'s
 * failure (a present refused other than for want of room). */
int32_t libui_zig_run(void* ctx) {
    return ui_run((ui_context_t*)ctx);
}

/* ui_pump: handle what is queued on the window's loop, then repaint; never
 * parks. Returns ui_loop_drain()'s result. */
int32_t libui_zig_pump(void* ctx) {
    return ui_pump((ui_context_t*)ctx);
}

/* The window's wasmos_sys_event_loop_t, for the app's own handlers and
 * intents. */
void* libui_zig_loop(void* ctx) {
    return ui_loop((ui_context_t*)ctx);
}

/* The window's endpoint: the loop receives on it, so it is the source of every
 * intent sent from that loop. */
int32_t libui_zig_event_endpoint(const void* ctx) {
    return ((const ui_context_t*)ctx)->event_endpoint;
}

/* Install the hook for WASMOS_IPC_HANGUP naming an endpoint other than the
 * compositor or the font service. ui_open zeroes the context, so this is set
 * after the open call. */
void libui_zig_set_hangup(void* ctx,
                          void (*cb)(struct ui_context* ctx, const wasmos_ipc_message_t* msg)) {
    ((ui_context_t*)ctx)->on_hangup = cb;
}

/* Set close_requested, as the compositor's CLOSE_REQUEST does: ui_run
 * destroys the window and returns once the handler that set it is done. */
void libui_zig_request_close(void* ctx) {
    ((ui_context_t*)ctx)->close_requested = 1;
}

/* Follow service `name` on the window's loop, through the watch set that also
 * follows "gfx" and "font": `on_bind` runs each time the name is bound to an
 * endpoint other than the last one reported, `on_fail` (may be NULL) if the
 * watch ends on its own. The record comes from the shim's arena and is never
 * freed; it lives as long as the process, like the context. Returns 0,
 * WASMOS_NOMEM when no record can be allocated, or wasmos_sys_svc_watch_start()'s
 * refusal. */
int32_t libui_zig_watch_service(void* ctx, const char* name, wasmos_sys_svc_bind_fn on_bind,
                                wasmos_sys_svc_fail_fn on_fail, void* user) {
    wasmos_sys_svc_watch_t* watch = (wasmos_sys_svc_watch_t*)malloc(sizeof(*watch));
    if (!watch)
        return WASMOS_NOMEM;
    int32_t rc = wasmos_sys_svc_watch_start(
        &((ui_context_t*)ctx)->watches, watch, name, 0, on_bind, on_fail, user);
    if (rc != 0)
        free(watch);
    return rc;
}

/* Fonts: ui_component_set_font, ui_font_face and the face metrics. A face
 * pointer is libui's ui_font_face_t, opaque to Zig; NULL means the window's own
 * font. */
int32_t libui_zig_set_font(void* ctx, int32_t id, int32_t font_id, int32_t font_px) {
    return ui_component_set_font((ui_context_t*)ctx, id, font_id, font_px);
}

void* libui_zig_font_face(void* ctx, int32_t font_id, int32_t px) {
    return ui_font_face((ui_context_t*)ctx, font_id, px);
}

int32_t libui_zig_face_px(const void* ctx, const void* face) {
    return ui_face_px((const ui_context_t*)ctx, (const ui_font_face_t*)face);
}

int32_t libui_zig_face_ascent(const void* ctx, const void* face) {
    return ui_face_ascent((const ui_context_t*)ctx, (const ui_font_face_t*)face);
}

/* Canvas: creation, its callbacks, keyboard focus, and the draw calls a paint
 * callback uses (libui_canvas.h, libui_text.h). */
int32_t libui_zig_create_canvas(void* ctx) {
    return ui_component_create_canvas((ui_context_t*)ctx);
}

int32_t libui_zig_set_canvas(void* ctx, int32_t id, ui_canvas_paint_cb_t paint,
                             ui_canvas_key_cb_t key, void* user) {
    return ui_component_set_canvas((ui_context_t*)ctx, id, paint, key, user);
}

int32_t libui_zig_set_canvas_wheel(void* ctx, int32_t id, ui_canvas_wheel_cb_t wheel) {
    return ui_component_set_canvas_wheel((ui_context_t*)ctx, id, wheel);
}

int32_t libui_zig_focus(void* ctx, int32_t id) {
    return ui_component_focus((ui_context_t*)ctx, id);
}

int32_t libui_zig_set_default_focus(void* ctx, int32_t id) {
    return ui_component_set_default_focus((ui_context_t*)ctx, id);
}

void libui_zig_fill(void* ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color,
                    ui_rect_t clip) {
    ui_canvas_fill((ui_context_t*)ctx, x, y, w, h, color, clip);
}

void libui_zig_blit(void* ctx, int32_t x, int32_t y, int32_t w, int32_t h, const uint8_t* pixels,
                    int32_t stride, uint32_t format, ui_rect_t clip) {
    ui_canvas_blit((ui_context_t*)ctx, x, y, w, h, pixels, stride, format, clip);
}

void libui_zig_draw_text(void* ctx, const void* face, int32_t x, int32_t y, const char* text,
                         uint32_t color, ui_rect_t clip) {
    ui_draw_text_in((ui_context_t*)ctx, (const ui_font_face_t*)face, x, y, text, color, clip);
}

int32_t libui_zig_measure_text(void* ctx, const void* face, const char* text) {
    return ui_measure_text_in((ui_context_t*)ctx, (const ui_font_face_t*)face, text);
}

/* The compositor's id of the window, 0 until it exists: what a dialog of
 * another process is made transient for (the file chooser's parent_window). */
int32_t libui_zig_window_id(const void* ctx) {
    return ((const ui_context_t*)ctx)->window_id;
}

/* Frames the compositor accepted: the first one on screen is what gives a new
 * window the focus. */
uint32_t libui_zig_presented_frames(const void* ctx) {
    return ((const ui_context_t*)ctx)->presented_frames;
}

/* Let the process of `endpoint` make its windows transient for this one. */
int32_t libui_zig_allow_transient(void* ctx, int32_t endpoint) {
    return ui_window_allow_transient((ui_context_t*)ctx, endpoint);
}

/* Corner radius of a component's background and border (0: square). */
void libui_zig_set_radius(void* ctx, int32_t id, int32_t radius) {
    ui_component_t* c = comp(ctx, id);
    if (c)
        c->radius = radius > 0 ? radius : 0;
}

/* A button's icon (UI_ICON_*) at `size_px` and its hover fill (0: none). */
int32_t libui_zig_set_button_icon(void* ctx, int32_t id, uint32_t icon, int32_t size_px,
                                  uint32_t hover_bg) {
    return ui_component_set_button_icon((ui_context_t*)ctx, id, icon, size_px, hover_bg);
}

/* List view (libui_list_view.h, libui_rows.h). */
int32_t libui_zig_create_list_view(void* ctx) {
    return ui_component_create_list_view((ui_context_t*)ctx);
}

/* The modern row style explorer uses, `row_h` tall (0: its default); with
 * `keep_unselected` the view may show no selection. */
int32_t libui_zig_list_style_modern(void* ctx, int32_t id, int32_t row_h, int32_t keep_unselected) {
    ui_row_style_t s = ui_row_style_modern();
    if (row_h > 0)
        s.row_h = row_h;
    s.keep_unselected = keep_unselected ? 1 : 0;
    return ui_component_set_row_style((ui_context_t*)ctx, id, &s);
}

int32_t libui_zig_list_append(void* ctx, int32_t id, const char* text) {
    return ui_component_list_append((ui_context_t*)ctx, id, text);
}

int32_t libui_zig_list_set_item(void* ctx, int32_t id, int32_t index, const char* text) {
    return ui_component_list_set_item((ui_context_t*)ctx, id, index, text);
}

void libui_zig_list_clear(void* ctx, int32_t id) {
    ui_component_collection_clear((ui_context_t*)ctx, id);
}

int32_t libui_zig_list_select(void* ctx, int32_t id, int32_t index) {
    return ui_component_list_select((ui_context_t*)ctx, id, index);
}

void libui_zig_set_list_select_action(void* ctx, int32_t id, ui_list_view_item_cb_t cb,
                                      void* user) {
    ui_component_set_list_view_select_action((ui_context_t*)ctx, id, cb, user);
}

void libui_zig_set_list_activate_action(void* ctx, int32_t id, ui_list_view_item_cb_t cb,
                                        void* user) {
    ui_component_set_list_view_activate_action((ui_context_t*)ctx, id, cb, user);
}

/* Slider (libui_slider.h). */
int32_t libui_zig_create_slider(void* ctx) {
    return ui_component_create_slider((ui_context_t*)ctx);
}

int32_t libui_zig_slider_set_range(void* ctx, int32_t id, int32_t max, int32_t step) {
    return ui_slider_set_range((ui_context_t*)ctx, id, max, step);
}

int32_t libui_zig_slider_set_value(void* ctx, int32_t id, int32_t value) {
    return ui_slider_set_value((ui_context_t*)ctx, id, value);
}

int32_t libui_zig_slider_get_value(void* ctx, int32_t id) {
    return ui_slider_get_value((ui_context_t*)ctx, id);
}

int32_t libui_zig_slider_set_action(void* ctx, int32_t id, ui_slider_cb_t cb, void* user) {
    return ui_slider_set_action((ui_context_t*)ctx, id, cb, user);
}

int32_t libui_zig_slider_set_colors(void* ctx, int32_t id, uint32_t track, uint32_t fill,
                                    uint32_t knob) {
    return ui_slider_set_colors((ui_context_t*)ctx, id, track, fill, knob);
}

#ifdef WASMOS_LIBUI_SHIM_TEST_SEAMS
/* Test seams: run canvas `id`'s render and key operations as a frame and a
 * focused key press would, without a compositor. Not compiled into a guest. */
void libui_shim_canvas_paint(void* ctx, int32_t id, ui_rect_t bounds, ui_rect_t clip) {
    ui_component_t* c = comp(ctx, id);
    if (c && c->type == UI_COMPONENT_CANVAS)
        ui_render_canvas((ui_context_t*)ctx, c, bounds, clip, 0);
}

/* Run slider `id`'s key operation as a focused key press would. */
void libui_shim_slider_key(void* ctx, int32_t id, uint32_t key) {
    ui_component_t* c = comp(ctx, id);
    if (c && c->type == UI_COMPONENT_SLIDER)
        ui_slider_handle_key((ui_context_t*)ctx, c, key);
}

void libui_shim_canvas_key(void* ctx, int32_t id, uint32_t key, uint32_t flags) {
    ui_component_t* c = comp(ctx, id);
    if (c && c->type == UI_COMPONENT_CANVAS) {
        ((ui_context_t*)ctx)->key_flags = flags;
        ui_canvas_handle_key((ui_context_t*)ctx, c, key);
    }
}

/* Give the window a `width` x `height` surface at `pixels` (0xAARRGGBB words),
 * as the compositor's mapping would; NULL takes it away. */
void libui_shim_map_surface(void* ctx, uint32_t* pixels, int32_t width, int32_t height) {
    ui_context_t* ui = (ui_context_t*)ctx;
    ui->mapped_base = (uint8_t*)pixels;
    ui->width = width;
    ui->height = height;
}
#endif
