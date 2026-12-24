/* font_probe - open one font handle and exit, or ask about someone else's.
 *
 * Usage: font_probe [handle | bench <n>]
 *
 * Without an argument it opens a FONT_ID_ROBOTO handle at 14 px and reports
 * "font-probe: handle <id>", or "font-probe: open failed <status>" when the
 * font service refuses it. It never closes the handle: there is no close
 * request, and ending is how a client gives its handles back.
 *
 * With a handle id it sends FONT_IPC_GET_METRICS_REQ for that handle and
 * reports "font-probe: metrics <status>". For a handle another client opened,
 * the service answers WASMOS_ERR_FONT_PERMISSION while the handle exists and
 * WASMOS_ERR_FONT_INVALID once it has been freed, which is how
 * tests/test_font_handle_reclaim.py observes that an ended client's handles
 * were released.
 *
 * With "bench <n>" it opens a handle, lends the service a text buffer READ and
 * a mask buffer WRITE (both owned here, released by the process's exit), and
 * times three request loops of <n> round trips each, one request in flight at
 * a time: FONT_IPC_GET_METRICS_REQ, FONT_IPC_MEASURE_GLYPH_REQ, and
 * FONT_IPC_RASTER_GLYPH_INTO_REQ for BENCH_TEXT. It reports
 * "font-probe: bench <op> n=<n> ticks=<t> hz=<WASMOS_SCHED_TICK_HZ>" per loop
 * (sched_ticks, so each total is accurate to a tick), then
 * "font-probe: bench glyphs w=<w> h=<h> x0=<x0> y0=<y0> advance=<a> sum=<hex>":
 * the MEASURE answer and an FNV-1a checksum of the w*h coverage mask RASTER
 * wrote. Every iteration must answer the same values (the mask is zeroed
 * before each RASTER), so a result that changes between iterations ends the
 * bench. Failures are reported as "font-probe: bench failed <op> <status>"
 * (a request the service refused), "bench failed unstable <op>" (an answer
 * that differs from the first), "bench failed mask <w*h>" (a run larger than
 * the mask buffer lent; the service writes w*h bytes unchecked, #555) and
 * "bench failed count" (<n> not a positive number).
 *
 * Either way "font-probe: no font service" means the name was not bound within
 * the deadline, and "font-probe: request failed <status>" that the request
 * itself could not be completed. Exits 0 when the service answered, 1
 * otherwise.
 *
 * Nothing here waits on a reply directly: the service name is awaited and the
 * request sent as futures on one event loop, which the loop below pumps until
 * they settle. */
#include <stdint.h>

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/font_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

#define PROBE_PX 14
#define PROBE_NAME_TIMEOUT_MS 5000

/* How often the loop wakes with nothing delivered, so the name watch's deadline
 * is checked even when no message arrives. */
#define PROBE_POLL_MS 100

/* The run the bench measures and rasterises, and the mask capacity it lends;
 * a run whose measured w*h exceeds it fails the bench. */
#define BENCH_TEXT "The quick brown fox jumps over the lazy dog"
#define BENCH_MASK_BYTES (4 * 4096)

/* Pump `loop` until `future` settles; returns its status and value. */
static int32_t probe_wait(wasmos_sys_event_loop_t* loop, wasmos_sys_svc_watch_set_t* set,
                          wasmos_future_t* future, uintptr_t* out_value) {
    int32_t status = -1;
    while (!wasmos_future_poll(future, &status, out_value)) {
        (void)wasmos_sys_event_loop_poll(loop, 1);
        wasmos_sys_svc_watch_set_expire(set);
    }
    return status;
}

/* Parse a positive decimal handle id; 0 when `text` is not one. */
static int32_t probe_parse_handle(const char* text) {
    int32_t value = 0;
    if (!text || !*text) {
        return 0;
    }
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || value > 100000000) {
            return 0;
        }
        value = value * 10 + (*text - '0');
    }
    return value;
}

/* Acquire a buffer of `bytes`, lend it to `service` with `flags` and map it
 * here. 0 on success; a negative code otherwise. */
static int32_t bench_buffer(int32_t service, int32_t bytes, int32_t flags, int32_t* out_id,
                            int32_t* out_borrow, uint8_t** out_ptr) {
    const int32_t id = wasmos_xfer_buffer_acquire(bytes);
    if (id < 0) {
        return id;
    }
    const int32_t borrow = wasmos_xfer_buffer_borrow(service, id, flags);
    if (borrow < 0) {
        return borrow;
    }
    const int32_t mapped = wasmos_xfer_buffer_map(id);
    if (mapped < 0) {
        return mapped;
    }
    *out_id = id;
    *out_borrow = borrow;
    *out_ptr = (uint8_t*)(uintptr_t)(uint32_t)mapped;
    return 0;
}

/* FNV-1a over `len` bytes. */
static uint32_t bench_fnv1a(const uint8_t* bytes, int32_t len) {
    uint32_t hash = 2166136261u;
    for (int32_t i = 0; i < len; ++i) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

/* Time `count` round trips of each request type; see the file comment. */
static int probe_bench(wasmos_sys_event_loop_t* loop, wasmos_sys_svc_watch_set_t* set,
                       int32_t service, int32_t reply_ep, int32_t handle, int32_t count) {
    static const char text[] = BENCH_TEXT;
    static const char* const names[3] = {"metrics", "measure", "raster"};
    static wasmos_sys_wasm_ipc_future_t req;
    const int32_t text_off = (int32_t)sizeof(font_raster_request_t);
    const int32_t text_len = (int32_t)(sizeof(text) - 1);
    int32_t text_id = 0, text_borrow = 0, mask_id = 0, mask_borrow = 0;
    uint8_t* text_ptr = NULL;
    uint8_t* mask_ptr = NULL;
    uintptr_t value = 0;
    int32_t glyph[3] = {0, 0, 0}; /* MEASURE's arg1..arg3 */
    int32_t mask_bytes = 0;
    uint32_t sum = 0;
    int32_t status =
        bench_buffer(service, 4096, WASMOS_BUFFER_GRANT_READ, &text_id, &text_borrow, &text_ptr);
    if (status == 0) {
        status = bench_buffer(service,
                              BENCH_MASK_BYTES,
                              WASMOS_BUFFER_GRANT_WRITE,
                              &mask_id,
                              &mask_borrow,
                              &mask_ptr);
    }
    if (status != 0) {
        printf("font-probe: bench failed buffers %d\n", (int)status);
        return 1;
    }
    font_raster_request_t* desc = (font_raster_request_t*)text_ptr;
    desc->handle_id = handle;
    desc->text_len = text_len;
    desc->mask_buffer_id = mask_id;
    desc->mask_borrow_id = mask_borrow;
    for (int32_t i = 0; i <= text_len; ++i) {
        text_ptr[text_off + i] = (uint8_t)text[i];
    }
    for (int op = 0; op < 3; ++op) {
        const int32_t start = wasmos_sched_ticks();
        for (int32_t i = 0; i < count; ++i) {
            if (op == 2) {
                memset(mask_ptr, 0, (size_t)mask_bytes);
            }
            wasmos_sys_wasm_ipc_future_init(&req, NULL, NULL);
            wasmos_future_t* future =
                op == 0 ? wasmos_sys_wasm_ipc_future_send(loop,
                                                          &req,
                                                          service,
                                                          reply_ep,
                                                          FONT_IPC_GET_METRICS_REQ,
                                                          handle,
                                                          0,
                                                          0,
                                                          0,
                                                          NULL)
                        : wasmos_sys_wasm_ipc_future_send(loop,
                                                          &req,
                                                          service,
                                                          reply_ep,
                                                          op == 1 ? FONT_IPC_MEASURE_GLYPH_REQ
                                                                  : FONT_IPC_RASTER_GLYPH_INTO_REQ,
                                                          text_id,
                                                          0,
                                                          text_off + text_len + 1,
                                                          text_borrow,
                                                          NULL);
            status = probe_wait(loop, set, future, &value);
            const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&req);
            if (status == 0 && (reply->type != FONT_IPC_RESP || reply->arg0 != WASMOS_ERR_NONE)) {
                status = reply->arg0 != 0 ? reply->arg0 : WASMOS_ERR_FONT_UNSUPPORTED;
            }
            if (status != 0) {
                printf("font-probe: bench failed %s %d\n", names[op], (int)status);
                return 1;
            }
            if (op == 0) {
                continue;
            }
            /* MEASURE and RASTER answer the same three words. */
            const int32_t words[3] = {reply->arg1, reply->arg2, reply->arg3};
            const uint32_t mask_sum = op == 2 ? bench_fnv1a(mask_ptr, mask_bytes) : 0u;
            if (op == 1 && i == 0) {
                glyph[0] = words[0];
                glyph[1] = words[1];
                glyph[2] = words[2];
            } else if (words[0] != glyph[0] || words[1] != glyph[1] || words[2] != glyph[2] ||
                       (op == 2 && i > 0 && mask_sum != sum)) {
                printf("font-probe: bench failed unstable %s\n", names[op]);
                return 1;
            }
            if (op == 2 && i == 0) {
                sum = mask_sum;
            }
        }
        if (op == 1) {
            mask_bytes = (glyph[0] & 0xFFFF) * ((glyph[0] >> 16) & 0xFFFF);
            if (mask_bytes <= 0 || mask_bytes > BENCH_MASK_BYTES) {
                printf("font-probe: bench failed mask %d\n", (int)mask_bytes);
                return 1;
            }
        }
        printf("font-probe: bench %s n=%d ticks=%d hz=%d\n",
               names[op],
               (int)count,
               (int)(wasmos_sched_ticks() - start),
               (int)WASMOS_SCHED_TICK_HZ);
    }
    printf("font-probe: bench glyphs w=%d h=%d x0=%d y0=%d advance=%d sum=0x%08x\n",
           (int)(glyph[0] & 0xFFFF),
           (int)((glyph[0] >> 16) & 0xFFFF),
           (int)(int16_t)(glyph[1] & 0xFFFF),
           (int)(int16_t)((glyph[1] >> 16) & 0xFFFF),
           (int)glyph[2],
           (unsigned)sum);
    return 0;
}

int main(void) {
    static wasmos_sys_event_loop_t loop;
    static wasmos_sys_svc_watch_set_t watches;
    static wasmos_sys_svc_await_t await_font;
    static wasmos_sys_wasm_ipc_future_t open_req;
    const int32_t reply_ep = wasmos_ipc_create_endpoint();
    uintptr_t value = 0;
    int32_t status;
    char arg_buf[32];
    char* args[4];
    const int arg_count = wasmos_startup_argv(arg_buf, sizeof(arg_buf), args, 4);
    const int bench = arg_count > 1 && strcmp(args[1], "bench") == 0;
    const int32_t bench_count = bench && arg_count > 2 ? probe_parse_handle(args[2]) : 0;
    const int32_t query = arg_count > 1 && !bench ? probe_parse_handle(args[1]) : 0;

    if (bench && bench_count <= 0) {
        printf("font-probe: bench failed count\n");
        return 1;
    }
    if (reply_ep < 0) {
        return 1;
    }
    wasmos_sys_event_loop_init(&loop, reply_ep, 0x100);
    loop.poll_timeout_ms = PROBE_POLL_MS;
    if (wasmos_sys_svc_watch_set_init(&watches, &loop, wasmos_startup_arg(0)) != 0) {
        return 1;
    }
    status =
        probe_wait(&loop,
                   &watches,
                   wasmos_sys_svc_await_start(&watches, &await_font, "font", PROBE_NAME_TIMEOUT_MS),
                   &value);
    if (status != 0) {
        printf("font-probe: no font service\n");
        return 1;
    }
    const int32_t service = (int32_t)value;
    wasmos_sys_wasm_ipc_future_init(&open_req, NULL, NULL);
    status = probe_wait(
        &loop,
        &watches,
        wasmos_sys_wasm_ipc_future_send(&loop,
                                        &open_req,
                                        service,
                                        reply_ep,
                                        query ? FONT_IPC_GET_METRICS_REQ : FONT_IPC_OPEN_FONT_REQ,
                                        query ? query : FONT_ID_ROBOTO,
                                        query ? 0 : PROBE_PX,
                                        0,
                                        0,
                                        NULL),
        &value);
    if (status != 0) {
        printf("font-probe: request failed %d\n", (int)status);
        return 1;
    }
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&open_req);
    if (query) {
        printf("font-probe: metrics %d\n", (int)reply->arg0);
        return 0;
    }
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0) {
        if (bench) {
            return probe_bench(
                &loop, &watches, service, reply_ep, (int32_t)reply->arg1, bench_count);
        }
        printf("font-probe: handle %d\n", (int)reply->arg1);
        return 0;
    }
    printf("font-probe: open failed %d\n", (int)reply->arg0);
    return 1;
}
