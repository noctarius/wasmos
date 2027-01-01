/* libsys_native.h - native (non-WASM) variant of libsys: function-pointer API
 * table (wasmos_driver_api_t) instead of hostcall imports, _native suffixes */
#ifndef WASMOS_LIBSYS_NATIVE_H
#define WASMOS_LIBSYS_NATIVE_H

#include <stdint.h>
#include "wasmos_native_driver.h"
#include "wasmos_driver_abi.h"
#include "wasmos/coroutine_native.h"
#include "wasmos/chan.h"

/* Note: this header does NOT include wasmos_cast.h and uses raw integer<->pointer
 * double-casts (with NOLINT below) rather than ptr_cast/addr_cast. It is consumed
 * by the native libsys Zig module (c_abi.h through `zig translate-c`), whose build
 * does not carry the libc include path, so wasmos_cast.h is unreachable there. */

#ifdef __cplusplus
extern "C" {
#endif

/* Bind the native slab allocator (heap_native.c) to the driver_api page hooks.
 * Call once at service startup before the first malloc/free/calloc/realloc. */
void wasmos_native_heap_init(wasmos_driver_api_t* api);

/* Pack the first min(name_len, 16) bytes of `name` into four IPC args (4 bytes
 * each, little-endian), zero-filling the rest. A longer name is TRUNCATED, and
 * a name that exactly fills 16 bytes carries no terminator. Unlike the WASM
 * wasmos_sys_ipc_pack_name16() the length is explicit, so embedded NULs are
 * preserved; a NULL name yields four zero args. */
void wasmos_sys_ipc_pack_name16_native(const uint8_t* name, uint32_t name_len,
                                       uint32_t out_args[4]);
/* Inverse of pack_name16_native(): writes at most out_len-1 bytes plus a NUL,
 * stopping early at the first zero byte. Does nothing for a NULL out or a zero
 * out_len. */
void wasmos_sys_ipc_unpack_name16_native(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3,
                                         uint8_t* out, uint32_t out_len);
/* Park a native service that has reached a terminal state: receives on
 * `receiver_endpoint` forever and DISCARDS everything, yielding whenever the
 * queue is empty. Does not return, except immediately when the api table lacks
 * ipc_recv or sched_current_pid. This yield-spins rather than blocking. */
void wasmos_sys_ipc_recv_loop_native(wasmos_driver_api_t* api, uint32_t receiver_endpoint);

/* Fixed capacities of a native event loop's two tables, both embedded by value
 * in wasmos_sys_native_event_loop_t. INTENT_MAX bounds the replies outstanding
 * at once, HANDLER_MAX the distinct message types with a handler; HANDLER_MAX
 * is larger than the WASM variant's because native drivers multiplex more
 * protocols on one endpoint.
 * TODO(#600): both are fixed: a 25th handler type or a 17th outstanding
 * request is refused, and a service registering per opcode cannot start. */
#define WASMOS_SYS_NATIVE_INTENT_MAX 16u
#define WASMOS_SYS_NATIVE_HANDLER_MAX 24u
/* Sentinel for "no endpoint" in the unsigned native endpoint space, which has
 * no negative values to spare (the WASM variant uses -1 instead). */
#define WASMOS_SYS_NATIVE_ENDPOINT_NONE 0xFFFFFFFFu

/* Random-helper statuses are the packed hrng domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_HRNG_*. */

/* Runs instead of on_resolve when an intent's reply can no longer come: the
 * kernel reported the end of the endpoint its request was sent to
 * (WASMOS_IPC_HANGUP naming it in arg0), and `status` is WASMOS_PEER_GONE.
 * Registered per intent with wasmos_sys_native_intent_on_reject. */
typedef void (*wasmos_sys_native_intent_reject_fn)(void* user, int32_t status);

/* Pending request awaiting the reply that carries its request_id from
 * `destination`, the endpoint it was sent to. The slot is freed
 * and cleared before on_resolve (or on_reject) runs, so the callback may issue
 * a new intent through the same table. */
typedef struct {
    uint8_t in_use;
    uint32_t request_id;
    void (*on_resolve)(void* user, const nd_ipc_message_t* msg);
    void* user;
    /* The endpoint the request was sent to; only a reply from it resolves the
     * intent (request ids are unique per sender only, #554), and a hangup
     * naming it releases the intent. */
    uint32_t destination;
    /* NULL for none: the hangup then releases the intent with no callback. */
    wasmos_sys_native_intent_reject_fn on_reject;
} wasmos_sys_native_intent_t;

/* Registered handler for a specific IPC message type; unlike an intent it
 * stays registered across deliveries. */
typedef struct {
    uint8_t in_use;
    uint32_t msg_type;
    void (*on_message)(void* user, const nd_ipc_message_t* msg);
    void* user;
} wasmos_sys_native_handler_t;

/* Endpoints one select set watches: the kernel's IPC_SELECT_EPS_MAX
 * (src/kernel/include/ipc.h). park() waits on one set over the receiver, the
 * added endpoints and the doorbells, so together they number at most this. */
#define WASMOS_SYS_NATIVE_LOOP_SELECT_EPS 8u
/* Endpoints a native loop takes messages from besides its receiver endpoint
 * (wasmos_sys_native_event_loop_add_endpoint), as in the WASM variant. They
 * share the select set with the doorbells: a loop with D doorbells holds at
 * most WASMOS_SYS_NATIVE_LOOP_SELECT_EPS - 1 - D added endpoints. */
#define WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS 7u
/* Doorbells a native loop takes (wasmos_sys_native_event_loop_add_doorbell), as
 * in the WASM variant, while the select set has room for them.
 * TODO(#1085): the slots are a fixed array; a third doorbell is refused with
 * WASMOS_FULL. */
#define WASMOS_SYS_NATIVE_LOOP_DOORBELLS 2u

/* The callback of a doorbell, a timer or a pre-park hook. It runs on the
 * poller's stack and must not block. */
typedef void (*wasmos_sys_native_loop_fn)(void* user);

/* One doorbell slot: a notification endpoint the service owns, which every poll
 * takes (api->ipc_notification_take) and answers by running on_ring when it was
 * raised. */
typedef struct {
    uint32_t endpoint;
    wasmos_sys_native_loop_fn on_ring;
    void* user;
} wasmos_sys_native_doorbell_t;

/* Caller-owned one-shot timer (wasmos_sys_native_event_loop_add_timer), as in
 * the WASM variant: linked into the loop's deadline-sorted list while armed,
 * unlinked before on_expire runs. deadline_tick is an api->sched_ticks value,
 * compared wrap-safe. */
typedef struct wasmos_sys_native_timer {
    struct wasmos_sys_native_timer* next;
    uint32_t deadline_tick;
    uint8_t armed;
    wasmos_sys_native_loop_fn on_expire;
    void* user;
} wasmos_sys_native_timer_t;

/* Caller-owned hangup hook (wasmos_sys_native_event_loop_add_hangup_hook): the
 * caller sets on_hangup and user; `next` is the loop's. */
typedef struct wasmos_sys_native_hangup_hook {
    struct wasmos_sys_native_hangup_hook* next;
    void (*on_hangup)(void* user, const nd_ipc_message_t* msg);
    void* user;
} wasmos_sys_native_hangup_hook_t;

/* Caller-owned pre-park hook (wasmos_sys_native_event_loop_add_park_hook): the
 * caller sets on_park and user; `next` is the loop's. */
typedef struct wasmos_sys_native_park_hook {
    struct wasmos_sys_native_park_hook* next;
    wasmos_sys_native_loop_fn on_park;
    void* user;
} wasmos_sys_native_park_hook_t;

/* Event loop state for native drivers: intent table for request/reply matching
 * and handler table for unsolicited message dispatch. Caller-owned; `api` is
 * the borrowed driver table every operation goes through, and next_request_id
 * is the per-loop counter intent_send() draws from, so concurrent loops in one
 * service need disjoint ranges. poll() never blocks. It takes messages from its
 * receiver endpoint and from every endpoint added with
 * wasmos_sys_native_event_loop_add_endpoint, in turn; msg->destination says
 * which. A service parks between polls, in its idle hook, with
 * wasmos_sys_native_event_loop_park, which waits on a select set over the
 * loop's endpoints and doorbells. The loop keeps the same doorbells, timers,
 * hangup hooks and pre-park hooks as the WASM variant
 * (docs/architecture/33-completion-ports.md, "Event-Loop Support"). */
typedef struct {
    wasmos_driver_api_t* api;
    uint32_t receiver_endpoint;
    uint32_t next_request_id;
    void (*default_on_message)(void* user, const nd_ipc_message_t* msg);
    void* default_user;
    wasmos_sys_native_intent_t intents[WASMOS_SYS_NATIVE_INTENT_MAX];
    wasmos_sys_native_handler_t handlers[WASMOS_SYS_NATIVE_HANDLER_MAX];
    uint32_t extra_endpoints[WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS];
    uint32_t extra_count;
    uint32_t take_cursor; /* where the next take starts (round robin) */
    wasmos_sys_native_doorbell_t doorbells[WASMOS_SYS_NATIVE_LOOP_DOORBELLS];
    uint32_t doorbell_count;
    /* Bumped by add_endpoint and add_doorbell. park() rebuilds its select set
     * (select_id, WASMOS_SYS_NATIVE_ENDPOINT_NONE until the first park) when
     * select_generation, the generation it was built for, differs. */
    uint32_t endpoint_generation;
    uint32_t select_generation;
    uint32_t select_id;
    wasmos_sys_native_timer_t* timers; /* armed, earliest deadline first */
    wasmos_sys_native_hangup_hook_t* hangup_hooks;
    wasmos_sys_native_park_hook_t* park_hooks;
} wasmos_sys_native_event_loop_t;

typedef struct wasmos_sys_native_random_request wasmos_sys_native_random_request_t;
/* Runs once per entropy request, with the packed hrng status (0 on success).
 * The request record and its destination buffer are the caller's again once it
 * returns. */
typedef void (*wasmos_sys_native_random_complete_fn)(void* user, int32_t status);

/* Caller-owned bridge between one non-blocking IPC request and a local future.
 * reply is copied before the future resolves, so its address remains valid for
 * the caller's operation lifetime. A reply_status callback returns zero to
 * resolve, a negative status to reject with it, or
 * WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT when it has sent a request on the same
 * record (wasmos_sys_native_ipc_future_send) -- the same one again, or the next
 * of an exchange the record carries from start to end: that reply settles
 * nothing and the future waits for the next one. Any other value -- RESENT with
 * no request in flight included -- rejects with
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS, because a future rejects only with a
 * negative status. The WASM bridge's contract is the same
 * (WASMOS_SYS_IPC_FUTURE_RESENT, doc 32 §51). */
typedef int32_t (*wasmos_sys_native_ipc_future_reply_status_fn)(void* user,
                                                                const nd_ipc_message_t* reply);
#define WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT 1

/* `active` is set between a successful send and the reply (or a cancel);
 * `reply` holds the last delivered message and is the value the future
 * resolves with. */
typedef struct {
    wasmos_future_t future;
    wasmos_promise_t promise;
    wasmos_sys_native_event_loop_t* loop;
    nd_ipc_message_t reply;
    wasmos_sys_native_ipc_future_reply_status_fn reply_status;
    void* user;
    uint32_t request_id;
    uint8_t active;
} wasmos_sys_native_ipc_future_t;

/* Body of a native service, run as the root coroutine so it may await futures
 * and yield. `runtime` is the service's coroutine runtime, for spawning further
 * coroutines. Its return value becomes the service's exit status. */
typedef int32_t (*wasmos_sys_native_service_main_fn)(wasmos_driver_api_t* api,
                                                     wasmos_native_coroutine_runtime_t* runtime,
                                                     void* user);

/* Optional idle hook. wasmos_sys_native_service_run() calls it once per pump
 * iteration, on the thread's own stack (outside every coroutine), in place of a
 * bare sched_yield, for as long as the root coroutine is alive. A service that
 * listens on endpoints can block here (e.g. via ipc_wait/ipc_select_wait)
 * instead of yield-spinning; it must fall back to sched_yield when other
 * coroutines are runnable (wasmos_native_coroutine_runtime_has_ready()) or
 * blocking is otherwise unsafe, so cooperative scheduling continues. A
 * coroutine must not block: while it waits, no other coroutine of the service
 * runs. In a ring-0 image the scheduler also refuses to suspend a thread whose
 * stack pointer lies outside the kernel's shared address range
 * (process_validate_thread_context, src/kernel/process.c), where a coroutine
 * stack in the image's own data lies. */
typedef void (*wasmos_sys_native_service_idle_fn)(void* user);

/* Caller-owned native service bootstrap. The loader-facing initialize() keeps
 * its ABI and delegates to service_run(), which executes main in root.
 * root_stack/root_stack_size are the borrowed stack the root coroutine runs on
 * (at least 1024 bytes, and in practice sized for the whole service's deepest
 * call chain); everything else is filled in by init()/run(). */
typedef struct {
    wasmos_native_coroutine_runtime_t runtime;
    wasmos_native_coroutine_t root;
    void* root_stack;
    size_t root_stack_size;
    wasmos_driver_api_t* api;
    wasmos_sys_native_service_main_fn main;
    wasmos_sys_native_service_idle_fn idle;
    void* user;
} wasmos_sys_native_service_t;

/* A native async service defines this one global configuration and implements
 * its main callback. libsys supplies async_initialize as the ELF entry point.
 * The service must be named `wasmos_async_service` for that entry to find it,
 * and must set root_stack, root_stack_size and main; idle and user are
 * optional. The embedded `service` is scratch state the entry initialises. */
typedef struct {
    wasmos_sys_native_service_t service;
    void* root_stack;
    size_t root_stack_size;
    wasmos_sys_native_service_main_fn main;
    wasmos_sys_native_service_idle_fn idle;
    void* user;
} wasmos_sys_native_async_service_config_t;

/* Caller-owned state of one entropy request. The hrng service caps a single
 * reply at HRNG_MAX_BYTES_PER_REQ, so `len` bytes are gathered as a chain of
 * `chunk_max`-sized requests, with `done` counting the bytes already copied
 * from the mapped transfer buffer `buffer` into `out`. float_out is set only by
 * random_float_async(), which draws into float_word and converts on completion.
 * Fields are runtime state: initialise via one of the *_async starters, not by
 * hand. */
struct wasmos_sys_native_random_request {
    wasmos_sys_native_event_loop_t* loop;
    uint32_t hrng_endpoint;
    uint32_t buffer_id;
    uint32_t chunk_max;
    uint32_t len;
    uint32_t done;
    uint8_t* buffer;
    uint8_t* out;
    uint32_t float_word;
    float* float_out;
    wasmos_sys_native_random_complete_fn on_complete;
    void* user;
};

/* Recursive mutex state; same binary layout as wasmos_mutex_t in libc/wasm. */
typedef struct {
    volatile uint32_t owner_tid;
    volatile uint32_t recursion_depth;
} wasmos_sys_mutex_t;

/* Static-initialiser form: an unlocked mutex. */
#define WASMOS_SYS_MUTEX_INITIALIZER {0u, 0u}

/* Receive on `receiver_endpoint` until a message carrying `request_id` arrives,
 * write it to out_message and return 0; returns the receive's own status when
 * it fails, or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL out_message or a missing
 * api entry. Messages with any other request_id are consumed and
 * DISCARDED, so this belongs on a private reply endpoint, never on a live
 * service endpoint. Blocks by yield-spinning: an empty queue yields and retries
 * forever, so a reply that never comes hangs the caller. */
int32_t wasmos_sys_ipc_recv_matching_native(wasmos_driver_api_t* api, uint32_t receiver_endpoint,
                                            uint32_t request_id, nd_ipc_message_t* out_message);
/* svc_lookup_native() retried up to `attempts` times (0 means one attempt),
 * yielding between tries so a service that has not registered yet gets a chance
 * to run. Each attempt consumes one request id from request_id_base upwards.
 * Returns the endpoint id (>= 0), or WASMOS_ERR_LIBSYS_NOT_REGISTERED once the
 * attempts are exhausted. */
int32_t wasmos_sys_svc_lookup_retry_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                           uint32_t source_endpoint, const uint8_t* name,
                                           uint32_t name_len, uint32_t request_id_base,
                                           uint32_t attempts);
/* Send, retrying up to `retries` times (0 means one attempt) with a yield
 * between tries. Returns 0 on success, the send status unchanged for any
 * failure other than a full destination queue, WASMOS_FULL once the retries
 * are used up, and WASMOS_ERR_LIBSYS_BAD_ARGS when the api table lacks ipc_send
 * or sched_current_pid. Does not wait for a reply. */
int32_t wasmos_sys_ipc_send_retry_native(wasmos_driver_api_t* api, uint32_t destination_endpoint,
                                         uint32_t source_endpoint, uint32_t msg_type,
                                         uint32_t request_id, uint32_t arg0, uint32_t arg1,
                                         uint32_t arg2, uint32_t arg3, uint32_t retries);
int32_t wasmos_sys_ipc_call_native(wasmos_driver_api_t* api, uint32_t source_endpoint,
                                   uint32_t destination, uint32_t request_id, uint32_t msg_type,
                                   uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3,
                                   nd_ipc_message_t* out_message);

/* Resolve `hostname` (length `hostname_len`, no NUL required) to an IPv4 address
 * through net.stack (NET_IPC_RESOLVE) - the native mirror of the WASM/libc
 * wasmos_net_resolve() helper (src/libc/include/wasmos/net.h). Synchronous from
 * the caller's view: it borrows the name to net-stack read-only and blocks on
 * `source_endpoint` for the reply via wasmos_sys_ipc_call_native(); net-stack
 * itself defers the reply until lwIP's DNS callback fires and never blocks. Use
 * only from native contexts that may block (not a single-threaded reactor - such
 * a service should issue NET_IPC_RESOLVE as an async intent instead). On success
 * returns 0 and writes the resolved address as a network-order IPv4 word (octet a
 * in the low byte) to *out_addr_no; returns a negative value on any failure. */
int32_t wasmos_sys_net_resolve_native(wasmos_driver_api_t* api, uint32_t source_endpoint,
                                      uint32_t stack_endpoint, const char* hostname,
                                      uint32_t hostname_len, uint32_t request_id,
                                      uint32_t* out_addr_no);
/* Register the calling context under `name` (packed into the four IPC args, so
 * at most 16 bytes; longer names are truncated) and block on `source_endpoint`
 * for the SVC_IPC_REGISTER_RESP. `source_endpoint` is both the endpoint being
 * registered and the one the reply lands on. Returns the reply's arg0, which
 * the process manager always sets to 0, or -1 when the api table is unusable,
 * the send fails, or the reply is not a register response.
 * TODO(#664): the bare -1 names no refusal, so a caller cannot tell an unusable
 * api table from a failed send or an unexpected reply. */
int32_t wasmos_sys_svc_register_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                       uint32_t source_endpoint, const uint8_t* name,
                                       uint32_t name_len, uint32_t request_id);
/* Resolve `name` (same 16-byte packing) to a service endpoint, blocking on
 * `source_endpoint` for the reply. Returns the endpoint id (>= 0);
 * WASMOS_ERR_LIBSYS_BAD_ARGS when the api table is unusable, the status of a
 * send or receive that failed, WASMOS_ERR_LIBSYS_UNEXPECTED_REPLY when the reply
 * is not a lookup response, or WASMOS_ERR_LIBSYS_NOT_REGISTERED for an unknown
 * name (which the process manager reports as 0xFFFFFFFF). */
int32_t wasmos_sys_svc_lookup_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                     uint32_t source_endpoint, const uint8_t* name,
                                     uint32_t name_len, uint32_t request_id);

/* Class-based service discovery for native drivers — mirrors the WASM/libc
 * wrappers (wasmos_svc_register_class / _lookup_class / _subscribe_class in
 * src/libc/include/wasmos/ipc.h) and the SVC_IPC_*_CLASS_* wire ABI in
 * wasmos_driver_abi.h. Unlike the WASM path these do not use read/write
 * hostcalls: xfer_buffer_acquire hands back a mapped pointer, so the descriptor
 * and returned entries are read/written in place. source_endpoint is the
 * caller's reply/control endpoint (distinct from a live service endpoint). */
int32_t wasmos_sys_svc_register_class_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                             uint32_t source_endpoint, uint32_t service_endpoint,
                                             const uint8_t* name, uint32_t name_len,
                                             const uint8_t* class_name, uint32_t class_len,
                                             uint32_t instance, uint32_t request_id);
/* As above, declaring `flags` (WASMOS_SVC_FLAG_*; unknown bits are dropped).
 * Mirrors wasmos_svc_register_class_flags in src/libc/include/wasmos/ipc.h. The
 * flag that exists today opts the service into the orderly shutdown sequence. */
int32_t wasmos_sys_svc_register_class_flags_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                                   uint32_t source_endpoint,
                                                   uint32_t service_endpoint, const uint8_t* name,
                                                   uint32_t name_len, const uint8_t* class_name,
                                                   uint32_t class_len, uint32_t instance,
                                                   uint32_t flags, uint32_t request_id);
int32_t wasmos_sys_svc_lookup_class_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                           uint32_t source_endpoint, const uint8_t* class_name,
                                           uint32_t class_len, svc_class_entry_t* out,
                                           uint32_t max_entries, uint32_t request_id);
int32_t wasmos_sys_svc_subscribe_class_native(wasmos_driver_api_t* api, uint32_t proc_endpoint,
                                              uint32_t source_endpoint, uint32_t notify_endpoint,
                                              const uint8_t* class_name, uint32_t class_len,
                                              uint32_t request_id);
/* Forward byte copy; the ranges must not overlap. A NULL dst or src makes it a
 * no-op, and len is not bounds-checked against either buffer. */
void wasmos_sys_byte_copy_native(uint8_t* dst, const uint8_t* src, uint32_t len);
/* Bounds-checked big-endian loads from a byte buffer, for parsing wire and
 * font formats without unaligned access. Each reads its width at `off` and
 * returns 0 having written *out, or -1 when data/out is NULL or the field would
 * run past data_len. `off + width` is computed in uint32 arithmetic, so an
 * offset within 4 bytes of UINT32_MAX wraps and the bound is not enforced. */
int32_t wasmos_sys_be_u16_native(const uint8_t* data, uint32_t data_len, uint32_t off,
                                 uint16_t* out);
int32_t wasmos_sys_be_i16_native(const uint8_t* data, uint32_t data_len, uint32_t off,
                                 int16_t* out);
int32_t wasmos_sys_be_u32_native(const uint8_t* data, uint32_t data_len, uint32_t off,
                                 uint32_t* out);
int32_t wasmos_sys_find_table_native(const uint8_t* data, uint32_t data_len, const uint8_t tag[4],
                                     uint32_t* out_offset);
/* Pack two values into the halves of one IPC arg: a (or its low 16 bits) in
 * bits 0-15, b in bits 16-31. The signed form truncates each operand to int16
 * first, so unpacking must sign-extend. */
uint32_t wasmos_sys_pack_u16_pair_native(uint32_t a, uint32_t b);
uint32_t wasmos_sys_pack_s16_pair_native(int32_t a, int32_t b);
/* Format `value` as "0x" plus exactly 8 lowercase hex digits, NUL-terminated.
 * Needs out_len >= 11 and returns the 10 characters written, or 0 (writing
 * nothing) when out is NULL or the buffer is too small. */
uint32_t wasmos_sys_hex_u32_native(uint32_t value, uint8_t* out, uint32_t out_len);
/* Bind a caller-owned loop to `api` and `receiver_endpoint` and clear both
 * tables. `request_id_base` seeds the counter intent_send() draws from; the
 * counter hands out ids 1..INT32_MAX only, positive read as the message's
 * signed word as WASM peers read it, so a base of 0 or past INT32_MAX starts
 * at 1 and the id after INT32_MAX is 1. Ignores
 * a NULL loop; a NULL api is stored and makes every later loop operation fail
 * rather than fault. */
void wasmos_sys_native_event_loop_init(wasmos_sys_native_event_loop_t* loop,
                                       wasmos_driver_api_t* api, uint32_t receiver_endpoint,
                                       uint32_t request_id_base);
/* Register (or replace) the handler for `msg_type`. Returns 0 on success,
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback, or
 * WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL when all WASMOS_SYS_NATIVE_HANDLER_MAX
 * slots are taken by other types. Registering the same type again rewrites its
 * callback and user pointer rather than consuming a second slot. */
int32_t wasmos_sys_native_event_register(wasmos_sys_native_event_loop_t* loop, uint32_t msg_type,
                                         void (*on_message)(void* user,
                                                            const nd_ipc_message_t* msg),
                                         void* user);
/* Install the fallback handler for messages that match no intent and no typed
 * handler. Returns 0 on success, WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or
 * callback. Replaces any previous default. */
int32_t wasmos_sys_native_event_set_default(wasmos_sys_native_event_loop_t* loop,
                                            void (*on_message)(void* user,
                                                               const nd_ipc_message_t* msg),
                                            void* user);
/* Send a request and register `on_resolve` for the reply that carries the
 * allocated request_id, reported through out_request_id (optional).
 * Non-blocking: the reply is delivered from event_loop_poll(). Returns 0 on
 * success; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback or an
 * unusable api table, WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL, or the transport's
 * own status when the send itself fails. The request_id counter advances even
 * on a failed send, and no intent slot is consumed. */
int32_t wasmos_sys_native_intent_send(wasmos_sys_native_event_loop_t* loop,
                                      uint32_t destination_endpoint, uint32_t source_endpoint,
                                      uint32_t msg_type, uint32_t arg0, uint32_t arg1,
                                      uint32_t arg2, uint32_t arg3,
                                      void (*on_resolve)(void* user, const nd_ipc_message_t* msg),
                                      void* user, uint32_t* out_request_id);
/* intent_send() with a caller-chosen `request_id`, for protocols where the id
 * is derived rather than allocated. It must be in 1..INT32_MAX and must not already be
 * pending on this loop; the loop's own counter is left untouched, so a caller
 * mixing both forms is responsible for keeping the ranges disjoint. Returns 0
 * on success; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or callback, an
 * unusable api table or an id outside 1..INT32_MAX,
 * WASMOS_ERR_LIBSYS_DUPLICATE_REQUEST_ID,
 * WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL, or the transport status when the send
 * fails. */
int32_t wasmos_sys_native_intent_send_with_request_id(
    wasmos_sys_native_event_loop_t* loop, uint32_t destination_endpoint, uint32_t source_endpoint,
    uint32_t request_id, uint32_t msg_type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
    uint32_t arg3, void (*on_resolve)(void* user, const nd_ipc_message_t* msg), void* user);
/* Drop local tracking of a pending request so its callback can no longer run.
 * The request itself is not recalled: a reply that arrives afterwards matches
 * no intent and falls through to the type handler or the default handler.
 * Silently does nothing for a NULL loop, an id outside 1..INT32_MAX, or an id
 * that is not pending. */
void wasmos_sys_native_intent_cancel(wasmos_sys_native_event_loop_t* loop, uint32_t request_id);

/* Give the pending intent `request_id` a reject callback: it runs, with
 * WASMOS_PEER_GONE, instead of on_resolve when the kernel reports the end of
 * the endpoint the request was sent to, and receives the intent's user
 * pointer. Call it right after the send, before the loop is polled again.
 * Returns 0; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or an id outside
 * 1..INT32_MAX; WASMOS_NOENT for an id that is not pending. */
int32_t wasmos_sys_native_intent_on_reject(wasmos_sys_native_event_loop_t* loop,
                                           uint32_t request_id,
                                           wasmos_sys_native_intent_reject_fn on_reject);
/* Dispatch at most `budget` queued messages (0 is treated as 1) and return how
 * many ran, or WASMOS_ERR_LIBSYS_BAD_ARGS when the loop has no usable
 * driver_api. Never blocks: a service that must sleep at idle parks in its
 * idle hook (wasmos_sys_native_event_loop_park).
 * Before it takes a message, every poll runs each expired timer and takes
 * every doorbell, running the callback of each raised one, whether or not the
 * poll then finds a message.
 * A WASMOS_IPC_HEALTH_REQ liveness probe is answered here with
 * WASMOS_IPC_HEALTH_RESP and reaches no intent or handler. A WASMOS_IPC_HANGUP
 * first releases every intent whose request went to the endpoint it names in
 * arg0, running each one's reject callback with WASMOS_PEER_GONE, and then runs
 * every hangup hook. Every message
 * other than a probe then goes to the matching intent, else the handler for its
 * type, else the default handler; a message matching none of those is still
 * counted as handled and dropped. An empty queue ends the drain early. An
 * endpoint whose receive fails, the receiver included, is passed over like an
 * empty one, so the return is the number of messages dispatched. */
int32_t wasmos_sys_native_event_loop_poll(wasmos_sys_native_event_loop_t* loop, uint32_t budget);
/* Take messages from `endpoint` as well as from the receiver endpoint: poll()
 * receives from each in turn, and a handler tells them apart by
 * msg->destination; an intent's reply is matched as always. An endpoint stays
 * with the loop for its life. Returns WASMOS_ERR_NONE; WASMOS_INVAL for a NULL
 * loop, IPC_ENDPOINT_NONE, or an endpoint the loop already takes from;
 * WASMOS_FULL past WASMOS_SYS_NATIVE_LOOP_EXTRA_ENDPOINTS, or when the
 * receiver, the added endpoints and the doorbells already fill park()'s select
 * set (WASMOS_SYS_NATIVE_LOOP_SELECT_EPS). */
int32_t wasmos_sys_native_event_loop_add_endpoint(wasmos_sys_native_event_loop_t* loop,
                                                  uint32_t endpoint);
/* Take the doorbell `endpoint`, a notification endpoint the service owns
 * (api->ipc_notification_create): every poll takes it and runs on_ring(user)
 * when it was raised, and park() wakes when it is raised. It is never received
 * from and stays with the loop for its life. Returns WASMOS_ERR_NONE;
 * WASMOS_INVAL for a NULL loop or callback, IPC_ENDPOINT_NONE, or an endpoint
 * the loop already takes from; WASMOS_FULL past
 * WASMOS_SYS_NATIVE_LOOP_DOORBELLS, or when the receiver, the added endpoints
 * and the doorbells already fill park()'s select set
 * (WASMOS_SYS_NATIVE_LOOP_SELECT_EPS). */
int32_t wasmos_sys_native_event_loop_add_doorbell(wasmos_sys_native_event_loop_t* loop,
                                                  uint32_t endpoint,
                                                  wasmos_sys_native_loop_fn on_ring, void* user);
/* Arm the caller-owned `timer` to run on_expire(user) once, deadline_ms
 * milliseconds from now in api->sched_ticks (WASMOS_SCHED_TICK_HZ), rounding
 * up; an armed timer is re-armed. Every poll runs the expired timers, and
 * park() is bounded by the earliest one. The record must stay live until it
 * expires or is cancelled. Returns WASMOS_ERR_NONE, or
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop, timer or callback, or an api
 * without sched_ticks. */
int32_t wasmos_sys_native_event_loop_add_timer(wasmos_sys_native_event_loop_t* loop,
                                               wasmos_sys_native_timer_t* timer,
                                               uint32_t deadline_ms,
                                               wasmos_sys_native_loop_fn on_expire, void* user);
/* Unlink `timer` if it is armed on the loop; otherwise a no-op. */
void wasmos_sys_native_event_loop_cancel_timer(wasmos_sys_native_event_loop_t* loop,
                                               wasmos_sys_native_timer_t* timer);
/* Add the caller-owned `hook` (on_hangup and user set by the caller): it runs
 * for every WASMOS_IPC_HANGUP the loop delivers, after the intents are released
 * and before the type or default handler, in the order hooks were added.
 * Adding a hook already on the list changes nothing. Returns WASMOS_ERR_NONE,
 * or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop, hook or callback. */
int32_t wasmos_sys_native_event_loop_add_hangup_hook(wasmos_sys_native_event_loop_t* loop,
                                                     wasmos_sys_native_hangup_hook_t* hook);
/* Remove `hook` from the hangup hooks; a hook not on the list is left alone. */
void wasmos_sys_native_event_loop_remove_hangup_hook(wasmos_sys_native_event_loop_t* loop,
                                                     wasmos_sys_native_hangup_hook_t* hook);
/* Add the caller-owned `hook` (on_park and user set by the caller): it runs at
 * the start of every park() that is to wait, ahead of the set it waits on and
 * the wait's bound, in the order hooks were added. A hook may remove itself from
 * its callback, never another hook: the pass reads the next hook before it runs
 * one, so removing (or freeing) a later hook cuts the pass short or runs a freed
 * record. Adding a hook already on the list changes nothing. Returns WASMOS_ERR_NONE,
 * or WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop, hook or callback. */
int32_t wasmos_sys_native_event_loop_add_park_hook(wasmos_sys_native_event_loop_t* loop,
                                                   wasmos_sys_native_park_hook_t* hook);
/* Remove `hook` from the pre-park hooks; a hook not on the list is left
 * alone. */
void wasmos_sys_native_event_loop_remove_park_hook(wasmos_sys_native_event_loop_t* loop,
                                                   wasmos_sys_native_park_hook_t* hook);
/* Park the calling thread until one of the loop's endpoints has a message, a
 * doorbell is raised, the earliest timer is due, or timeout_ms elapses (0 =
 * no bound but the timers). For a service's idle hook, between polls; it
 * dequeues nothing. The wait is on a select set over the receiver endpoint, the
 * added endpoints and the doorbells, built on the first park and rebuilt
 * (api->ipc_select_destroy + api->ipc_select_listen) whenever
 * endpoint_generation has changed since. The pre-park hooks run first; the set
 * is built and the wait bounded after them, so an endpoint or doorbell a hook
 * adds is watched by this wait and a timer a hook arms bounds it. A timer
 * already due before the hooks returns at once with no hook and no wait; one a
 * hook makes due returns after the hooks with no wait. Returns WASMOS_ERR_NONE
 * after any wake or timeout;
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL loop or an api without the select or
 * sched_current_pid hooks (or sched_ticks while a timer is armed); or the
 * negative code of a select set the kernel would not build or a wait that
 * failed. The adds keep the set within WASMOS_SYS_NATIVE_LOOP_SELECT_EPS. */
int32_t wasmos_sys_native_event_loop_park(wasmos_sys_native_event_loop_t* loop,
                                          uint32_t timeout_ms);

/* ---------------------------------------------------- service-name watches
 *
 * The native variant of the WASM watches in wasmos/libsys.h ("service-name
 * watches"): same contract, same subscribe-then-lookup order, same status codes,
 * over a native event loop and api->sched_ticks; the process manager's end
 * with a subscribe or lookup pending fails the watch with WASMOS_PEER_GONE.
 * Implemented by src/shared/libsys/svc_watch.c, the source the WASM watches
 * are built from, compiled with WASMOS_COROUTINES_RUNTIME_NATIVE. */

typedef struct wasmos_sys_native_svc_watch wasmos_sys_native_svc_watch_t;
typedef void (*wasmos_sys_native_svc_bind_fn)(void* user, wasmos_sys_native_svc_watch_t* watch,
                                              uint32_t endpoint);
typedef void (*wasmos_sys_native_svc_fail_fn)(void* user, wasmos_sys_native_svc_watch_t* watch,
                                              int32_t status);

typedef struct {
    wasmos_sys_native_event_loop_t* loop;
    uint32_t proc_endpoint;
    uint32_t next_cookie;
    wasmos_sys_native_svc_watch_t* head;
} wasmos_sys_native_svc_watch_set_t;

/* ZERO before the first start. `endpoint` is the last endpoint reported,
 * meaningful iff `bound`. */
struct wasmos_sys_native_svc_watch {
    wasmos_sys_native_svc_watch_set_t* set;
    wasmos_sys_native_svc_watch_t* next;
    wasmos_sys_native_svc_bind_fn on_bind;
    wasmos_sys_native_svc_fail_fn on_fail;
    void* user;
    uint32_t endpoint;
    uint32_t buffer_id;
    uint32_t subscribe_request;
    uint32_t lookup_request;
    uint32_t cookie;
    uint32_t deadline_tick;
    uint8_t bound;
    uint8_t has_buffer;
    uint8_t has_deadline;
    uint8_t active;
    char name[WASMOS_SVC_NAME_MAX];
};

typedef struct {
    wasmos_sys_native_svc_watch_t watch;
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_native_svc_await_t;

int32_t wasmos_sys_native_svc_watch_set_init(wasmos_sys_native_svc_watch_set_t* set,
                                             wasmos_sys_native_event_loop_t* loop,
                                             uint32_t proc_endpoint);
int32_t wasmos_sys_native_svc_watch_start(wasmos_sys_native_svc_watch_set_t* set,
                                          wasmos_sys_native_svc_watch_t* watch, const char* name,
                                          int32_t timeout_ms, wasmos_sys_native_svc_bind_fn on_bind,
                                          wasmos_sys_native_svc_fail_fn on_fail, void* user);
void wasmos_sys_native_svc_watch_stop(wasmos_sys_native_svc_watch_t* watch);
void wasmos_sys_native_svc_watch_forget(wasmos_sys_native_svc_watch_t* watch);
void wasmos_sys_native_svc_watch_set_expire(wasmos_sys_native_svc_watch_set_t* set);
wasmos_future_t* wasmos_sys_native_svc_await_start(wasmos_sys_native_svc_watch_set_t* set,
                                                   wasmos_sys_native_svc_await_t* await,
                                                   const char* name, int32_t timeout_ms);

/* ------------------------------------------------------------ sysfs owners
 *
 * The native variant of the WASM sysfs owner helper in wasmos/libsys.h
 * ("sysfs owners"; docs/architecture/40-sysfs.md): the same mechanism,
 * batching, replay, refusal reporting and lifetimes, over a native event loop.
 * It finds sysfs through the `sysfs` class (subscribe first, enumerate on the
 * subscription's answer), sends the owner's registrations and unregistrations
 * one at a time in the order they were made, registers everything again
 * whenever a sysfs appears, and answers SYSFS_RENDER_REQ by calling the owner's
 * render function with the node's token. Every request is a loop intent or a
 * handler on the owner's loop: nothing blocks, and answers and renders are
 * served from wasmos_sys_native_event_loop_poll().
 *
 * Buffers. Requests waiting to be sent are held in a transfer buffer the
 * helper acquires, writes through its mapping and never lends; it grows as
 * needed, so the helper needs no heap. Each REGISTER descriptor is a buffer
 * the owner acquires and lends READ to sysfs, released when sysfs answers
 * (docs/architecture/12-dma-transfers.md). A render maps the buffer sysfs lent
 * READ|WRITE (xfer_buffer_lent_borrow on the request's source, then
 * xfer_buffer_map_borrowed), reads and writes only within the size of that
 * mapping, and unmaps it before answering, on every path. A buffer that is
 * not the requesting sysfs's own READ|WRITE lend is refused
 * WASMOS_ERR_SYSFS_BAD_REQUEST without being mapped, as the WASM helper
 * refuses it. Implemented by src/shared/libsys/sysfs_owner.c, the source the
 * WASM helper is built from, compiled with WASMOS_COROUTINES_RUNTIME_NATIVE.
 *
 * Differences from the WASM helper: the native helper serves LEAF renders
 * only -- it installs no STREAM handlers, so an owner using it registers no
 * STREAM and no LISTED_DIR (SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ are answered
 * WASMOS_ERR_SYSFS_BAD_REQUEST); and its queue and each descriptor are bounded
 * by WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX, since the driver API reports no
 * transfer-buffer capacity.
 *
 * The owner's loop. The loop the owner is bound to serves nothing but the
 * owner: its handlers take every SVC_IPC_CLASS_EVENT, SYSFS_RENDER_REQ,
 * SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ the loop receives, and its receiver
 * endpoint is the one requests go out from and answers come back to -- the
 * endpoint sysfs records as the owner's and sends renders to. Its request_id
 * base is non-zero. A native service with a main loop of its own gives the
 * owner a second endpoint (api->ipc_create_endpoint) and a second
 * wasmos_sys_native_event_loop_t on it, with a request_id range disjoint from
 * the main loop's, and polls both on every pass. Neither loop blocks, so the
 * service sleeps at idle on a select set watching both endpoints
 * (api->ipc_select_listen once, then api->ipc_select_wait with its idle
 * timeout) rather than on api->ipc_wait over its main endpoint alone, which
 * would leave a render waiting until that timeout. A sysfs's end is reported
 * on the owner's endpoint, the one it sent to, so the owner's loop sees it. */

/* The most bytes one render writes; on_render gets a buffer of at most this
 * many, on the stack of the loop's poll. */
#define WASMOS_SYS_NATIVE_SYSFS_RENDER_MAX 512u
/* The most bytes of unsent requests the helper holds, and the largest REGISTER
 * descriptor it builds: below the transfer capacity up to which sysfs accepts a
 * descriptor (the kernel's xfer_buffer_size for TRANSFER, 2 MiB). */
#define WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX 65536u

typedef struct wasmos_sys_native_sysfs_owner wasmos_sys_native_sysfs_owner_t;
/* Write the value of the node `token` names, newline-terminated, into `out`
 * (`cap` bytes) and return its length; or return a negative packed code,
 * WASMOS_ERR_SYSFS_NODE_GONE for a token the owner no longer knows. */
typedef int32_t (*wasmos_sys_native_sysfs_render_fn)(void* user, uint64_t token, char* out,
                                                     uint32_t cap);
/* A sysfs appeared: add the whole tree (wasmos_sys_native_sysfs_owner_add).
 * The helper flushes when this returns. */
typedef void (*wasmos_sys_native_sysfs_replay_fn)(void* user,
                                                  wasmos_sys_native_sysfs_owner_t* owner);
/* A request was not applied: sysfs refused it (`status` its packed code,
 * `index` the entry it refused for a REGISTER, 0 for an UNREGISTER), it could
 * not be sent (WASMOS_ERR_SYSFS_BAD_REQUEST, index 0), or the peer it went to
 * ended before answering (WASMOS_PEER_GONE, index 0: sysfs for a REGISTER or
 * UNREGISTER, the process manager for the class subscription or lookup). None
 * of the request's entries are registered. The requests after it are still
 * sent; after a WASMOS_TIMEOUT -- sysfs could not settle the owner's
 * entitlement in time -- the queue is dropped and on_replay runs again
 * instead. */
typedef void (*wasmos_sys_native_sysfs_refused_fn)(void* user, int32_t status, int32_t index);

/* Caller-owned state of one owner. Runtime state; set up by
 * wasmos_sys_native_sysfs_owner_init(), not by hand. Buffer ids are
 * meaningful only while their has_* flag is set. */
struct wasmos_sys_native_sysfs_owner {
    wasmos_sys_native_event_loop_t* loop;
    uint32_t proc_endpoint;
    /* The sysfs registrations go to; WASMOS_SYS_NATIVE_ENDPOINT_NONE when none
     * is known. */
    uint32_t sysfs_endpoint;
    wasmos_sys_native_sysfs_render_fn on_render;
    wasmos_sys_native_sysfs_replay_fn on_replay;
    wasmos_sys_native_sysfs_refused_fn on_refused;
    void* user;
    /* Class-name buffers, each held until its answer; lookup_buf maps the
     * lookup's, which the answer's entry is read from. */
    uint32_t subscribe_bid;
    uint32_t lookup_bid;
    uint8_t* lookup_buf;
    /* Requests not yet sent, in order: [queue_head, queue_len) of the
     * queue_cap bytes `queue` maps. */
    uint8_t* queue;
    uint32_t queue_bid;
    uint32_t queue_cap;
    uint32_t queue_len;
    uint32_t queue_head;
    uint32_t sent_bid;     /* the REGISTER descriptor in flight */
    uint32_t sent_request; /* the intent of the request in flight */
    uint8_t has_subscribe;
    uint8_t has_lookup;
    uint8_t has_queue;
    uint8_t has_sent;
    uint8_t in_flight; /* a REGISTER or UNREGISTER awaits its answer */
};

/* Bind an owner to `loop` (initialised, its api table set, serving nothing but
 * this owner; see "The owner's loop" above), install its handlers, and start
 * finding sysfs. on_refused may be NULL. Returns 0;
 * WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL argument, a loop whose api table lacks
 * an entry the helper calls, or proc_endpoint WASMOS_SYS_NATIVE_ENDPOINT_NONE;
 * WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL; WASMOS_NOMEM when the class name could
 * not be staged; or the status of a subscription that could not be sent. */
int32_t wasmos_sys_native_sysfs_owner_init(wasmos_sys_native_sysfs_owner_t* owner,
                                           wasmos_sys_native_event_loop_t* loop,
                                           uint32_t proc_endpoint,
                                           wasmos_sys_native_sysfs_render_fn on_render,
                                           wasmos_sys_native_sysfs_replay_fn on_replay,
                                           wasmos_sys_native_sysfs_refused_fn on_refused,
                                           void* user);

/* Queue one node for registration (the wasmos_sysfs_entry_t fields; `target`
 * is the LINK target, NULL otherwise). parent_token 0 makes `name` a path from
 * /sys. Sent at the next flush. Returns 0, also when no sysfs is known and the
 * node is dropped; WASMOS_ERR_LIBSYS_BAD_ARGS for a NULL or uninitialised
 * owner or a malformed entry (token 0, an empty or over-long name, a target on
 * anything but a LINK or a LINK without one); WASMOS_NOMEM when the queue
 * could not grow. */
int32_t wasmos_sys_native_sysfs_owner_add(wasmos_sys_native_sysfs_owner_t* owner,
                                          uint64_t parent_token, uint64_t token, uint8_t kind,
                                          const char* name, const char* target);

/* Queue the removal of the node `token` names and everything below it. Sent at
 * the next flush, after every request queued before it. Returns as _add;
 * token 0 is WASMOS_ERR_LIBSYS_BAD_ARGS. */
int32_t wasmos_sys_native_sysfs_owner_unregister(wasmos_sys_native_sysfs_owner_t* owner,
                                                 uint64_t token);

/* Send the next queued request if none is in flight; the rest follow, one per
 * answer, in the order they were made. One REGISTER carries one subtree: a
 * queued add and the adds after it whose parent is a node of that request. */
void wasmos_sys_native_sysfs_owner_flush(wasmos_sys_native_sysfs_owner_t* owner);

/* Zero the record and put its future back in the pending state, with
 * `reply_status` (optional; NULL accepts every reply) as the resolve/reject
 * decision. Required before the first send and before every reuse. */
void wasmos_sys_native_ipc_future_init(wasmos_sys_native_ipc_future_t* operation,
                                       wasmos_sys_native_ipc_future_reply_status_fn reply_status,
                                       void* user);
/* Issue the request as a loop intent and return the record's future, or NULL
 * when loop/operation is NULL, the record is already in flight, or its future
 * has already settled (call init() again to reuse it). A failed send returns
 * the future ALREADY REJECTED rather than NULL, so a non-NULL return does not
 * imply the request is on the wire. out_request_id (optional) receives the
 * allocated id, or 0 when nothing was sent.
 * The destination is awaited first (api->ipc_peer_await on the source
 * endpoint, which must be one of the loop's), so its end reaches the loop as a
 * hangup even if it never answers, and that hangup rejects every future
 * addressed to it with WASMOS_PEER_GONE. A destination with no owner left
 * rejects the future with WASMOS_PEER_GONE and nothing is sent; so does a loop
 * whose api lacks ipc_peer_await or sched_current_pid, with
 * WASMOS_ERR_LIBSYS_BAD_ARGS. */
wasmos_future_t* wasmos_sys_native_ipc_future_send(wasmos_sys_native_event_loop_t* loop,
                                                   wasmos_sys_native_ipc_future_t* operation,
                                                   uint32_t destination_endpoint,
                                                   uint32_t source_endpoint, uint32_t msg_type,
                                                   uint32_t arg0, uint32_t arg1, uint32_t arg2,
                                                   uint32_t arg3, uint32_t* out_request_id);
/* Stops local reply tracking and rejects the future. This does not cancel the
 * transport request; a late reply then matches no intent and falls through
 * to the loop's type handler or default handler, exactly like the WASM variant
 * (wasmos_sys_wasm_ipc_future_cancel). */
void wasmos_sys_native_ipc_future_cancel(wasmos_sys_native_ipc_future_t* operation, int32_t status);
/* Zero a caller-owned service record and record the root coroutine's stack.
 * The stack is borrowed and must stay mapped for the whole run. Ignores a NULL
 * service. */
void wasmos_sys_native_service_init(wasmos_sys_native_service_t* service, void* root_stack,
                                    size_t root_stack_size);
/* Start `main` as the root coroutine and pump it until it exits: each pass runs
 * one ready coroutine and then, while the root is alive, calls the service's
 * idle hook (or sched_yield when there is none) on the thread's own stack.
 * Returns main's return value, or WASMOS_ERR_DRIVER_EVENT_LOOP for a NULL
 * argument, a root stack below 1024 bytes, a root coroutine that will not
 * start, or a runtime error. Blocks
 * for the service's entire lifetime; `api` and `user` are borrowed for that
 * long. Set service->idle before calling if the service should sleep at idle. */
int32_t wasmos_sys_native_service_run(wasmos_sys_native_service_t* service,
                                      wasmos_driver_api_t* api,
                                      wasmos_sys_native_service_main_fn main, void* user);
/* Start a non-blocking entropy request. Callers retain `request` and `out`
 * until `on_complete` runs, and drive completion through
 * wasmos_sys_native_event_loop_poll(). Gathers `len` bytes into `out` as chunks
 * of at most HRNG_MAX_BYTES_PER_REQ. Returns 0 once the first chunk is on the
 * wire, after which the outcome is reported only through on_complete; a
 * negative packed WASMOS_ERR_HRNG_* means nothing was started and on_complete
 * will NOT run: INVALID for a rejected argument, NOT_READY when no transfer
 * buffer could be acquired or granted, IO_ERROR when the first request could
 * not be sent. The provider's end with a chunk outstanding (a hangup naming
 * `hrng_endpoint`) completes the request with WASMOS_PEER_GONE. */
int32_t wasmos_sys_native_random_bytes_async(wasmos_sys_native_event_loop_t* loop,
                                             uint32_t hrng_endpoint, uint8_t* out, uint32_t len,
                                             wasmos_sys_native_random_request_t* request,
                                             wasmos_sys_native_random_complete_fn on_complete,
                                             void* user);
/* random_bytes_async() for a single uint32: draws sizeof(uint32_t) bytes
 * straight into *out_value, whose byte order is whatever the entropy source
 * produced. Same return convention as random_bytes_async(). */
int32_t wasmos_sys_native_random_int_async(wasmos_sys_native_event_loop_t* loop,
                                           uint32_t hrng_endpoint, uint32_t* out_value,
                                           wasmos_sys_native_random_request_t* request,
                                           wasmos_sys_native_random_complete_fn on_complete,
                                           void* user);
/* random_bytes_async() for a float uniformly distributed in [0, 1): the drawn
 * word is buffered in the request and its top 24 bits are converted into
 * *out_value only when the request completes successfully. Same return
 * convention as random_bytes_async(); *out_value is untouched on failure. */
int32_t wasmos_sys_native_random_float_async(wasmos_sys_native_event_loop_t* loop,
                                             uint32_t hrng_endpoint, float* out_value,
                                             wasmos_sys_native_random_request_t* request,
                                             wasmos_sys_native_random_complete_fn on_complete,
                                             void* user);

/* Reset a mutex to unlocked. Only valid before first use or when the caller
 * knows nobody holds it; it does not release a held lock, it forgets it.
 * NULL is ignored. */
static inline void wasmos_sys_mutex_init(wasmos_sys_mutex_t* mutex) {
    if (!mutex) {
        return;
    }
    mutex->owner_tid = 0u;
    mutex->recursion_depth = 0u;
}

/* Acquire without waiting: returns 0 when the lock is held by this thread
 * (including a recursive re-entry), 1 when another thread holds it, and -1 for
 * a NULL argument, an api table without mutex_try_lock, or a rejected call.
 * TODO(#664): this and the two wasmos_sys_mutex_* calls below return a bare -1
 * that names none of those refusals. */
static inline int32_t wasmos_sys_mutex_try_lock(wasmos_driver_api_t* api,
                                                wasmos_sys_mutex_t* mutex) {
    if (!api || !mutex || !api->mutex_try_lock) {
        return -1;
    }
    return api->mutex_try_lock((uint64_t)(uintptr_t)mutex); // NOLINT(wasmos-reinterpret-cast)
}

/* Acquire, yielding between attempts until it succeeds. Returns 0 once held,
 * or -1 for a NULL argument, an api table without sched_yield, or a rejected
 * call; it never returns 1. Contention is a yield-spin, not a sleep. Must not
 * be called from inside a coroutine that another coroutine on the same worker
 * would have to run to release the lock. */
static inline int32_t wasmos_sys_mutex_lock(wasmos_driver_api_t* api, wasmos_sys_mutex_t* mutex) {
    int32_t rc = -1;
    if (!api || !mutex || !api->sched_yield) {
        return -1;
    }
    /* TODO(user-mutex-futex): add a sleep/wake path so contended user mutexes
     * stop yield-spinning once the kernel grows a futex-style primitive. */
    for (;;) {
        rc = wasmos_sys_mutex_try_lock(api, mutex);
        if (rc != 1) {
            return rc;
        }
        api->sched_yield();
    }
}

/* Release one level of ownership; the mutex only becomes free when the
 * recursion depth reaches zero. Returns 0 on success, or <0 for a NULL
 * argument, an api table without mutex_unlock, or a caller that is not the
 * owner. */
static inline int32_t wasmos_sys_mutex_unlock(wasmos_driver_api_t* api, wasmos_sys_mutex_t* mutex) {
    if (!api || !mutex || !api->mutex_unlock) {
        return -1;
    }
    return api->mutex_unlock((uint64_t)(uintptr_t)mutex); // NOLINT(wasmos-reinterpret-cast)
}

/* --- completion channels (wasmos/chan.h; docs/architecture/33-completion-ports.md) ---
 *
 * The loop-less cores of wasmos/chan.h over the native driver API
 * (src/libsys/common/chan.c, glue src/libsys/native/chan_native.c, both
 * compiled into the module with heap_native.c), and the loop form on the
 * native event loop, as in the WASM libsys (wasmos/libsys.h). */

/* The kernel ops over the native driver API; `k` is the module's API. */
extern const wasmos_sys_chan_kops_t wasmos_sys_chan_kops_native;

int32_t wasmos_sys_native_chan_client_init(wasmos_sys_chan_client_t* cl, wasmos_driver_api_t* api,
                                           uint32_t hangup_endpoint);
int32_t wasmos_sys_native_chan_service_init(wasmos_sys_chan_service_t* svc,
                                            wasmos_driver_api_t* api,
                                            const wasmos_sys_chan_limits_t* limits,
                                            const wasmos_sys_chan_service_ops_t* ops, void* user);

/* A caller-owned future for an open, a close or a detach, as
 * wasmos_sys_chan_wait_t in the WASM libsys. */
typedef struct {
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_native_chan_wait_t;

/* A caller-owned request record, as wasmos_sys_chan_call_t in the WASM
 * libsys. */
typedef struct {
    wasmos_sys_chan_op_t op;
    wasmos_future_t future;
    wasmos_promise_t promise;
} wasmos_sys_native_chan_call_t;

/* The loop form of the client and of the service, with the contracts of
 * their WASM namesakes (wasmos/libsys.h) on the native event loop. */
wasmos_future_t* wasmos_sys_native_chan_open(wasmos_sys_native_event_loop_t* loop,
                                             wasmos_sys_chan_t* chan,
                                             wasmos_sys_native_chan_wait_t* wait,
                                             uint32_t service_endpoint, uint32_t protocol,
                                             const wasmos_sys_chan_params_t* params,
                                             int32_t timeout_ms);
wasmos_future_t* wasmos_sys_native_chan_submit(wasmos_sys_chan_t* chan,
                                               wasmos_sys_native_chan_call_t* call, uint32_t opcode,
                                               const void* payload, uint32_t length,
                                               uint32_t result_max, int32_t timeout_ms,
                                               uint32_t flags);
wasmos_future_t* wasmos_sys_native_chan_submit_to(wasmos_sys_chan_t* chan,
                                                  wasmos_sys_native_chan_call_t* call,
                                                  uint32_t opcode, const void* payload,
                                                  uint32_t length,
                                                  const wasmos_sys_chan_target_t* target,
                                                  int32_t timeout_ms, uint32_t flags);
wasmos_future_t* wasmos_sys_native_chan_close(wasmos_sys_chan_t* chan,
                                              wasmos_sys_native_chan_wait_t* wait,
                                              int32_t timeout_ms);
wasmos_future_t* wasmos_sys_native_chan_detach_buffer(wasmos_sys_chan_t* chan, uint32_t buffer_id,
                                                      wasmos_sys_native_chan_wait_t* wait);
/* The callback core of wasmos_sys_native_chan_open: open `chan` on the client
 * of `loop` (created by the loop's first open) and run on_open(user, status)
 * when the open ends, from a later poll of the loop. Returns 0 once the open
 * has started, else WASMOS_INVAL for a NULL loop or channel, WASMOS_NOMEM,
 * the loop's refusal of the client's doorbell, or wasmos_sys_chan_open_cb's
 * code; on_open does not run then. wasmos_sys_chan_open_loop_cb's contract
 * (wasmos/libsys.h) on the native loop. */
int32_t wasmos_sys_native_chan_open_loop_cb(wasmos_sys_native_event_loop_t* loop,
                                            wasmos_sys_chan_t* chan, uint32_t service_endpoint,
                                            uint32_t protocol,
                                            const wasmos_sys_chan_params_t* params,
                                            int32_t timeout_ms, wasmos_sys_chan_status_cb on_open,
                                            void* user);
/* Bind the loop-form client of `chan` to its native loop again if the loop
 * was re-initialised since, as every loop-form call does first; a caller
 * driving a loop-form channel through the callback cores calls it before
 * each. Returns 0, WASMOS_INVAL for a channel of no loop-form client, or
 * WASMOS_ERR_CHAN_CLOSED for one whose loop has gone. */
int32_t wasmos_sys_native_chan_loop_bind(wasmos_sys_chan_t* chan);
int32_t wasmos_sys_native_chan_serve(wasmos_sys_native_event_loop_t* loop,
                                     wasmos_sys_chan_service_t* svc,
                                     const wasmos_sys_chan_limits_t* limits,
                                     const wasmos_sys_chan_service_ops_t* ops, void* user);

#ifdef __cplusplus
}
#endif

#endif
