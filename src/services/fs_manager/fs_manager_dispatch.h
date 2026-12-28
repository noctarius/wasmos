/* fs_manager_dispatch.h - when fs-manager takes a record off a client's SQ
 *
 * A channel client's SQ is its queue (docs/architecture/33-completion-
 * ports.md, "How fs-manager serves channels", "Taking requests"): fs-manager
 * takes the record at the head of a client's SQ only when it can forward it,
 * and otherwise answers WASMOS_SYS_CHAN_DEFER, which leaves the record in the
 * SQ with nothing about it held in fs-manager. The record at the head is
 * taken when:
 *  - it is EXEMPT -- a CLOSE, or a READ on a sysfs descriptor (a stream READ,
 *    capped per context at intake instead, FSMGR_CLIENT_STREAM_READS) --
 *    always, past every bound below;
 *  - otherwise, the client's context has fewer than FSMGR_CLIENT_INFLIGHT
 *    COUNTED requests in flight, AND, for an ORDERED request (READ, WRITE or
 *    SEEK on a descriptor that is not sysfs's), that descriptor has nothing
 *    ordered in flight: the backend never holds two of them, so POSIX offset
 *    semantics hold across both hops without the backend ordering anything;
 *  - and fs-manager can allocate its request record and the context's state.
 *    A failed allocation defers the record (fsmgr_dispatch_alloc_failed) while
 *    a record is live, and the next record freed owes a resume
 *    (fsmgr_dispatch_record_freed); with no record live nothing would resume
 *    it, and the caller answers it WASMOS_NOMEM.
 *
 * A context that had a record deferred owes a resume
 * (wasmos_sys_chan_service_resume, by the caller) when its count falls or
 * one of its descriptors' ordered request ends; a context that never deferred
 * owes none, so a request's end costs no doorbell. The round-robin across
 * channels is the channel library's scan.
 *
 * State per context exists only while it has something in flight or a
 * deferral owed; it is created by a request, never by an open.
 *
 * State is keyed by context id. A context's id is its process's pid at
 * creation (docs/architecture/06-memory-management.md, mm_context_t) and pids
 * are never reused within a boot (08-threading-and-lifecycle.md), so a dead
 * context's records, ending after fsmgr_dispatch_forget, find no state and
 * never a later process's.
 *
 * Host-buildable: tests/unit/test_fs_manager_dispatch.c links this unit
 * alone. */
#ifndef WASMOS_FS_MANAGER_DISPATCH_H
#define WASMOS_FS_MANAGER_DISPATCH_H

#include <stdint.h>

/* Counted requests one channel client context holds at fs-manager. */
#define FSMGR_CLIENT_INFLIGHT 8u

/* A decision on the record at the head of a client's SQ. */
#define FSMGR_DISPATCH_TAKE 0
#define FSMGR_DISPATCH_DEFER 1
#define FSMGR_DISPATCH_NOMEM 2

/* What the head record is. `fd` is the client's descriptor for an ordered
 * request, else -1; descriptors are below 32 (FSMGR_CLIENT_FD_CAP). */
typedef struct {
    uint8_t exempt;  /* CLOSE, or a stream READ */
    uint8_t ordered; /* READ, WRITE or SEEK on a descriptor that is not sysfs's */
    int32_t fd;
} fsmgr_dispatch_req_t;

typedef struct fsmgr_dispatch_ctx {
    struct fsmgr_dispatch_ctx* next;
    uint32_t context;
    uint32_t inflight; /* counted requests taken and not yet ended */
    uint32_t busy_fds; /* bit fd: an ordered request on fd is in flight */
    uint8_t deferred;  /* a record of this context was deferred since the last resume */
} fsmgr_dispatch_ctx_t;

typedef struct {
    fsmgr_dispatch_ctx_t* contexts;
    uint8_t alloc_deferred; /* a record was deferred for want of memory */
} fsmgr_dispatch_t;

/* Memory for one context's state, or NULL; and its return. Provided by the
 * linking unit (malloc in the service, a failing one in the host test). */
void* fsmgr_dispatch_mem_alloc(uint32_t size);
void fsmgr_dispatch_mem_free(void* p);

void fsmgr_dispatch_init(fsmgr_dispatch_t* d);

/* Decide on `req` at the head of a channel of `context` and, on TAKE, count
 * it: a counted request raises the context's count, an ordered one marks its
 * descriptor busy. A DEFER marks the context as owing a resume. A context
 * whose state cannot be allocated is FSMGR_DISPATCH_NOMEM, nothing counted or
 * owed: the caller handles it as a failed record allocation. Returns
 * FSMGR_DISPATCH_TAKE, FSMGR_DISPATCH_DEFER or FSMGR_DISPATCH_NOMEM. */
int fsmgr_dispatch_take(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req);

/* Undo a TAKE whose record could not be allocated (it is deferred). */
void fsmgr_dispatch_untake(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req);

/* A taken request of `context` ended (its record was freed). Returns 1 when
 * the caller owes the service a resume: the context had a record deferred,
 * which may now be taken. */
int fsmgr_dispatch_end(fsmgr_dispatch_t* d, uint32_t context, const fsmgr_dispatch_req_t* req);

/* A record allocation (or a context's state, FSMGR_DISPATCH_NOMEM) failed
 * and its request was deferred: the next record freed owes a resume. */
void fsmgr_dispatch_alloc_failed(fsmgr_dispatch_t* d);

/* A record was freed. Returns 1 when a request was deferred for want of one:
 * the caller owes the service a resume. */
int fsmgr_dispatch_record_freed(fsmgr_dispatch_t* d);

/* The context's counted requests in flight (0 for a context with no state). */
uint32_t fsmgr_dispatch_inflight(const fsmgr_dispatch_t* d, uint32_t context);

/* The context ended: forget its state (its records end on their own; their
 * late fsmgr_dispatch_end finds nothing, since the id is never reused). */
void fsmgr_dispatch_forget(fsmgr_dispatch_t* d, uint32_t context);

#endif
