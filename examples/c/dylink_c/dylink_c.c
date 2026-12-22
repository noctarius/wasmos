/* dylink_c - a C main module that is not position-independent and takes the
 * service runtime from libsys.wlp and the C library from libc.wlp
 * (docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages").
 * It is a fixed-layout main module: the libraries are placed in its library
 * region, below its data, and it links neither libc.a nor libsys.a.
 *
 * The runtime in libsys.wlp resumes a task and dispatches a continuation whose
 * functions are in this module, through the link set's table. malloc is
 * libc.wlp's, and its heap is this module's own: a block lies between the
 * __heap_base this module exports and the end of its initial memory. The
 * standard streams are libc.wlp's too: the result line goes to stdout through
 * fprintf and is flushed, which a module that reaches no data of the library
 * can do because the streams are function values (Regression: #688).
 *
 * It takes CBOR and vector images from libcbor.wlp and libvg.wlp as well: a
 * map written with libcbor's writer reads back by key, and an 8x4 SVG
 * rectangle measures 8 x 4 and rasterizes opaque red. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wasmos/coroutine_wasm.h>
#include <wasmos/libcbor.h>
#include <wasmos/libvg.h>

/* The end of this module's data, where its heap starts (wasm-ld). */
extern unsigned char __heap_base;

/* [link] initial_memory in linker.metadata. */
#define INITIAL_MEMORY (1024u * 1024u)
#define BLOCK_SIZE (384u * 1024u)

typedef struct {
    int steps;
} counter_t;

static int32_t count_to_three(void* user, uintptr_t* out_value) {
    counter_t* c = user;
    if (++c->steps < 3) {
        return wasmos_wasm_coroutine_yield();
    }
    *out_value = 7u;
    return WASMOS_WASM_TASK_COMPLETE;
}

static int32_t times_six(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)user;
    *out_value = value * 6u;
    return 0;
}

static int heap_is_this_modules(void) {
    unsigned char* block = malloc(BLOCK_SIZE);
    if (!block) {
        return 0;
    }
    uintptr_t at = (uintptr_t)block;
    int inside = at >= (uintptr_t)&__heap_base && at + BLOCK_SIZE <= INITIAL_MEMORY;
    free(block);
    return inside;
}

/* Writes {"n": 42, "s": "hi"} and reads both values back by key: *n and the
 * text into `s` (`cap` bytes). Returns 0 or the first failing call's code. */
static int32_t cbor_round_trip(uint64_t* n, char* s, uint32_t cap) {
    wasmos_cbor_writer_t* w = NULL;
    wasmos_cbor_reader_t* r = NULL;
    const uint8_t* data = NULL;
    uint32_t len = 0;
    int32_t rc = wasmos_cbor_writer_new(&w);
    if (rc == 0)
        rc = wasmos_cbor_writer_begin_map(w, 2u);
    if (rc == 0)
        rc = wasmos_cbor_writer_put_text(w, "n", 1u);
    if (rc == 0)
        rc = wasmos_cbor_writer_put_uint(w, 42u);
    if (rc == 0)
        rc = wasmos_cbor_writer_put_text(w, "s", 1u);
    if (rc == 0)
        rc = wasmos_cbor_writer_put_text(w, "hi", 2u);
    if (rc == 0)
        rc = wasmos_cbor_writer_end(w);
    if (rc == 0)
        rc = wasmos_cbor_writer_data(w, &data, &len);
    if (rc == 0)
        rc = wasmos_cbor_reader_new(data, len, &r);
    if (rc == 0)
        rc = wasmos_cbor_reader_enter(r);
    if (rc == 0)
        rc = wasmos_cbor_reader_find(r, "s", 1u);
    if (rc == 0)
        rc = wasmos_cbor_reader_get_text(r, s, cap, &len);
    if (rc == 0)
        rc = wasmos_cbor_reader_find(r, "n", 1u);
    if (rc == 0)
        rc = wasmos_cbor_reader_get_uint(r, n);
    if (rc == 0)
        rc = wasmos_cbor_reader_leave(r);
    wasmos_cbor_reader_free(r);
    wasmos_cbor_writer_free(w);
    return rc;
}

/* An 8 x 4 opaque red rectangle. */
static const char k_svg[] = "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='4'>"
                            "<rect width='8' height='4' fill='#ff0000'/></svg>";

/* Parses k_svg into *w and *h and rasterizes it at 8 x 4 into `rgba`.
 * Returns 0 or the first failing call's code. */
static int32_t vg_rectangle(float* w, float* h, uint8_t rgba[8 * 4 * 4]) {
    wasmos_vg_t* image = NULL;
    int32_t rc = wasmos_vg_parse_svg(k_svg, sizeof(k_svg) - 1u, &image);
    if (rc == 0)
        rc = wasmos_vg_size(image, w, h);
    if (rc == 0)
        rc = wasmos_vg_rasterize(image, 8u, 4u, rgba, 8u * 4u);
    wasmos_vg_free(image);
    return rc;
}

int main(void) {
    wasmos_wasm_runtime_t runtime;
    wasmos_wasm_coroutine_t task = {0};
    wasmos_future_continuation_t then = {0};
    counter_t counter = {0};
    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_t* done = wasmos_async_start(&runtime, &task, count_to_three, &counter);
    wasmos_future_t* product = wasmos_future_then(&runtime, done, &then, times_six, NULL, NULL);
    wasmos_wasm_coroutine_run(&runtime);
    int32_t status = -1;
    uintptr_t value = 0;
    if (!product || !wasmos_future_poll(product, &status, &value)) {
        printf("dylink_c: not settled\n");
        return 1;
    }
    fprintf(stdout,
            "dylink_c: %d %u heap %s\n",
            counter.steps,
            (unsigned)value,
            heap_is_this_modules() ? "ok" : "elsewhere");
    uint64_t n = 0;
    char text[8] = {0};
    float w = 0.0f, h = 0.0f;
    static uint8_t rgba[8 * 4 * 4];
    int32_t cbor_rc = cbor_round_trip(&n, text, sizeof(text));
    int32_t vg_rc = vg_rectangle(&w, &h, rgba);
    /* Pixel (2, 1), inside the rectangle: R and A. */
    const uint8_t* px = &rgba[(1u * 8u + 2u) * 4u];
    fprintf(stdout,
            "dylink_c: cbor %d %u %s vg %d %d %d %u %u\n",
            (int)cbor_rc,
            (unsigned)n,
            text,
            (int)vg_rc,
            (int)w,
            (int)h,
            (unsigned)px[0],
            (unsigned)px[3]);
    fflush(stdout);
    return 0;
}
