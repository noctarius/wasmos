/* test_wasm_event_loop_layout.c - pins the wasm32 layout of the WASM event
 * loop record, wasmos_sys_event_loop_t (wasmos/libsys.h).
 *
 * The record is caller-owned and the bindings mirror it:
 * src/libc/rust/coroutine.rs and src/libc/zig/coroutine.zig declare its fields
 * in order, and src/libc/go/coroutine.go holds it as an opaque blob of its
 * size (test_go_abi_sizes.c pins that). The loop that reads and writes it is
 * src/shared/libsys/event_loop.c, compiled into libc; a field that moved in
 * the C record would be read by a Rust or Zig guest from its old place with no
 * compile error on either side.
 *
 * Compiled for wasm32 and never linked; the assertions are the whole test. A
 * failing one means the C record changed: fields are only ever appended, so
 * the bindings grow at the end with it. */
#include <stddef.h>

#include "wasmos/libsys.h"

#define WASMOS_LOOP_FIELD_AT(field, offset)                                                        \
    _Static_assert(offsetof(wasmos_sys_event_loop_t, field) == (offset),                           \
                   "wasmos_sys_event_loop_t." #field " moved; the Rust, Zig and Go bindings "      \
                   "mirror it at byte " #offset)

WASMOS_LOOP_FIELD_AT(receiver_endpoint, 0);
WASMOS_LOOP_FIELD_AT(select_id, 4);
WASMOS_LOOP_FIELD_AT(next_request_id, 8);
WASMOS_LOOP_FIELD_AT(default_on_message, 12);
WASMOS_LOOP_FIELD_AT(default_user, 16);
WASMOS_LOOP_FIELD_AT(intents, 20);
WASMOS_LOOP_FIELD_AT(handlers, 276);
WASMOS_LOOP_FIELD_AT(poll_timeout_ms, 532);
WASMOS_LOOP_FIELD_AT(on_timeout, 536);
WASMOS_LOOP_FIELD_AT(timeout_user, 540);
WASMOS_LOOP_FIELD_AT(intent_destination, 544);
WASMOS_LOOP_FIELD_AT(extra_endpoints, 608);
WASMOS_LOOP_FIELD_AT(extra_count, 636);
WASMOS_LOOP_FIELD_AT(take_cursor, 640);
WASMOS_LOOP_FIELD_AT(intent_on_reject, 644);
WASMOS_LOOP_FIELD_AT(doorbells, 708);
WASMOS_LOOP_FIELD_AT(doorbell_count, 732);
WASMOS_LOOP_FIELD_AT(timers, 736);
WASMOS_LOOP_FIELD_AT(hangup_hooks, 740);
WASMOS_LOOP_FIELD_AT(park_hooks, 744);
_Static_assert(sizeof(wasmos_sys_event_loop_t) == 748u, "wasmos_sys_event_loop_t size changed");

/* The table entries the bindings mirror inside the record. */
_Static_assert(sizeof(wasmos_sys_intent_t) == 16u, "wasmos_sys_intent_t size changed");
_Static_assert(sizeof(wasmos_sys_handler_t) == 16u, "wasmos_sys_handler_t size changed");
_Static_assert(sizeof(wasmos_sys_doorbell_t) == 12u, "wasmos_sys_doorbell_t size changed");

_Static_assert(sizeof(void*) == 4u, "test_wasm_event_loop_layout must be built for wasm32");
