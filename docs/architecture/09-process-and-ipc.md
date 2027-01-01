## Process Model and IPC

> **Documentation status: Mixed reference and proposal.** Process, endpoint,
> transfer-buffer, and service-registry sections describe implemented behavior.
> Future transport and asynchronous IPC sections are labelled as proposals.

This document covers the WASMOS process model, the IPC transport layer, the
select-set and poll-hub mechanisms, the futex primitive, the `int 0x80` syscall
ABI, the process manager (`proc` endpoint), and the `libsys` event-loop helpers.
The authoritative sources are `src/kernel/ipc.c`, `src/kernel/syscall.c`,
`src/kernel/process.c`, `src/kernel/sched_event.c`, `src/kernel/poll.c`,
`src/kernel/futex.c`, `src/kernel/process_manager*.c`, and
`src/drivers/include/wasmos_driver_abi.h`.

---

### Process Lifecycle

Threads within a process have a parallel state machine (see
`07-scheduling-and-preemption.md`).

```
UNUSED ‖ DEAD ──spawn──► NEW ──► READY ⇄ RUNNING ⇄ BLOCKED
                                   │  (NEW and any live state)
                                   ▼
                                ZOMBIE ──► REAPING ──► DEAD (slot reusable)
```

| `process_state_t`        | Value | Meaning                                                      |
|--------------------------|-------|--------------------------------------------------------------|
| `PROCESS_STATE_UNUSED`   | 0     | Slot never used                                              |
| `PROCESS_STATE_READY`    | 1     | Live and runnable (`PROCESS_STATE_ALIVE` is an alias)        |
| `PROCESS_STATE_RUNNING`  | 2     | Live; a thread is on a CPU                                   |
| `PROCESS_STATE_BLOCKED`  | 3     | Live; waiting                                                |
| `PROCESS_STATE_ZOMBIE`   | 4     | Ended; awaiting reap                                         |
| `PROCESS_STATE_REAPING`  | 6     | Reap in progress; table entry still valid                    |
| `PROCESS_STATE_NEW`      | 7     | Slot claimed; being built                                    |
| `PROCESS_STATE_DEAD`     | 8     | Reaped; slot free for the next spawn                         |

A process becomes zombie when its last thread exits, when `process_kill` is
called, or when a `WASMOS_SYSCALL_EXIT` syscall fires.  Zombie processes are
explicitly reaped by a waiting parent (`process_wait`) or auto-reaped
(`auto_reap = 1`) when no waiter exists.

A process the system cannot run without is marked **critical**
(`process_set_critical`). Its end, for any reason, logs `[kernel] critical
process <name> (pid N) ended (...)` and panics with `critical_process_ended`
from the exit path itself, so it does not depend on any other process running.
Kernel init marks the supervisor, the one process whose death leaves nobody to
act on a death ([Drivers and Services](15-drivers-and-services.md)). Critical
*units* are the supervisor's policy, not this flag.

---

### Process Identity

Every process has three identifiers:

| Field        | Purpose                                         |
|--------------|-------------------------------------------------|
| `pid`        | Scheduler identity; used for wait, kill, status |
| `context_id` | Memory + capability + IPC ownership scope       |
| `main_tid`   | Main thread; additional threads can be spawned  |

`pid` and `context_id` are distinct: capability grants, endpoint ownership, and
MM regions are keyed by `context_id`, not `pid`.  Multiple threads within one
process share the same `context_id` and address space.

---

### Process Ownership and Trust

The kernel-owned `init` task (spawned by `kmain`) is the root parent for the
first generation of kernel-started processes.  It spawns the supervisor,
fs-manager, fs-tmpfs, fs-init and device-manager from the initfs, then waits
for fs-manager to report `/wasmos` mounted before loading `sysinit` from it.

The process manager (`proc` endpoint) is the privileged mediator for all
further process lifecycle operations.  It:

- Validates capability profiles at spawn time from WASMOS-APP metadata
- Assigns `io.port`, `irq.route`, `mmio.map`, `dma.buffer`, `system.control`
  grants per declared profile
- Maintains the service registry (name → endpoint)
- Enforces owner-context restrictions on wait, kill, and status. A
  `PROC_IPC_KILL` is judged against its sender (`process_kill_for`), not the
  PM: a parent may kill its own child, and nothing else

---

### Syscall ABI

Ring3 user processes communicate with the kernel through `int 0x80` (a DPL3
gate) on x86_64 and `svc #0` from EL0 on aarch64. Both reach
`syscall_dispatch(syscall_frame_t *frame)`; the per-arch trap stubs are in
`wasmos/syscall_native.h`.

**Register convention:**

| x86_64 | aarch64 | Role                                                                        |
|--------|---------|-----------------------------------------------------------------------------|
| `RAX`  | `x8` in, `x0` out | Syscall ID (see `wasmos_syscall_id_t`); primary return value on completion |
| `RDI`  | `x0`    | arg0                                                                        |
| `RSI`  | `x1`    | arg1                                                                        |
| `RDX`  | `x2`; `x1` out | arg2 / secondary return (`IPC_CALL` reply `arg0`, `THREAD_JOIN` and `WAIT` exit status, on success) |
| `RCX`  | `x3`    | arg3                                                                        |
| `R8`   | `x4`    | arg4                                                                        |
| `R9`   | `x5`    | arg5                                                                        |

All 32-bit-field syscall arguments are validated as 32-bit-clean.

**Syscall table:**

| ID | Name            | Args                                                      | Returns                              |
|----|-----------------|-----------------------------------------------------------|--------------------------------------|
| 0  | `NOP`           | —                                                         | 0                                    |
| 1  | `GETPID`        | —                                                         | `pid`                                |
| 2  | `EXIT`          | `RDI=exit_status (i32)`                                   | does not return                      |
| 3  | `YIELD`         | —                                                         | 0                                    |
| 4  | `WAIT`          | `RDI=child_pid`                                           | `RAX=0`/error, `RDX=exit status`     |
| 5  | `IPC_NOTIFY`    | `RDI=endpoint`                                            | `ipc_result_t`                       |
| 6  | `IPC_CALL`      | `RDI=dst, RSI=type, RDX=arg0, RCX=arg1, R8=arg2, R9=arg3` | `RAX=ipc_result_t`, `RDX=reply.arg0` |
| 7  | `GETTID`        | —                                                         | current `tid`                        |
| 8  | `THREAD_YIELD`  | —                                                         | 0                                    |
| 9  | `THREAD_EXIT`   | `RDI=exit_status (i32)`                                   | does not return                      |
| 10 | `THREAD_CREATE` | `RDI=entry_rip, RSI=user_stack_top`                       | `tid` or a negative packed code     |
| 11 | `THREAD_JOIN`   | `RDI=target_tid`                                          | `RAX=0`, `RDX=exit status`; or a negative packed code |
| 12 | `THREAD_DETACH` | `RDI=target_tid`                                          | 0 or a negative packed code          |
| 13 | `NOTIFY_READY`  | —                                                         | 0                                    |
| 14 | `MUTEX_TRY_LOCK` | `RDI=user_mutex_ptr`                                     | 0 acquired, 1 busy, -1 invalid       |
| 15 | `MUTEX_UNLOCK`  | `RDI=user_mutex_ptr`                                      | 0 or -1                              |
| 16 | `WARP_RETURN`   | internal to the WARP ring-3 runtime                       | —                                    |
| 17 | `WARP_MEMORY_HELPER` | internal to the WARP ring-3 runtime                  | —                                    |
| 18 | `EXIT_REASON`   | `RDI=exit_status (i32), RSI=PROC_EXIT_REASON_*`           | does not return, or a negative code when refused |

A WARP guest's host calls are system calls too, numbered from
`WARP_HC_SYSCALL_BASE` ([WARP Ring 3](31-warp-ring3-implementation.md)).

An error is a negative code from `abi/errors.yaml`, sign-extended into `RAX`;
the codes each call answers are listed in
[11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md)
and `src/kernel/include/syscall.h`.

`WAIT` and `THREAD_JOIN` park the caller with `process_set_blocked`, yield
`PROCESS_RUN_BLOCKED` and test again after each wake; the target's exit wakes
them through `process_wake_waiters` and `process_wake_thread_joiner`.

`IPC_CALL` is a synchronous request/reply primitive.  It uses a per-process
source endpoint, sends to the destination, then calls
`ipc_recv_blocking_for(source_endpoint)`. A reply whose `request_id` differs is
kept in the slot's pending ring; a matching one is accepted only from the
expected endpoint and owner context, and dropped otherwise. A send that fails
returns its `ipc_result_t`, and no peer await is registered (see
[Peer Hangup](#peer-hangup)).

---

### IPC Transport Layer

The kernel IPC layer (`src/kernel/ipc.c`) provides two endpoint types and the
send, receive, notify, wait and select operations on them.

#### Endpoint Types

| `ipc_endpoint_type_t`            | Purpose                                                 |
|----------------------------------|---------------------------------------------------------|
| `IPC_ENDPOINT_TYPE_MESSAGE`      | Bounded FIFO message queue; used for all service IPC    |
| `IPC_ENDPOINT_TYPE_NOTIFICATION` | Saturating counter; raised by its owner, the kernel, or a granted context; coalescing, never refused |

**Message endpoint**: FIFO queue of `IPC_QUEUE_DEPTH = 32` messages.
**Notification endpoint**: `notify_count` saturating counter, and the grant
list of the contexts its owner lets raise it
([Notify Grants](#notify-grants-peer-doorbells)).

#### `ipc_endpoint_t` Structure

```c
typedef struct {
    idtable_header_t    header;       /* id, owner_context_id, in_use */
    ipc_endpoint_type_t type;
    ksync_spinlock_t    lock;
    ipc_message_t       queue[IPC_QUEUE_SLOTS]; /* IPC_QUEUE_DEPTH + 1 */
    uint32_t            head, tail, count;
    uint32_t            notify_count;
    uint32_t            refused_count;           /* sends refused, and the last one's */
    uint32_t            last_refused_type;       /*   type, request id and source */
    uint32_t            last_refused_request_id;
    uint32_t            last_refused_source;
    sched_event_t       event;        /* wait_list of blocked receivers */
    poll_struct_t      *poll_struct;  /* push-model poll hub (lazy-allocated) */
    ipc_owed_t         *contacts;     /* hangups owed to the destinations of its sends */
    uint32_t            contact_count;
    uint32_t            contacts_overflowed;     /* a contact record could not be allocated */
    ipc_owed_t         *pending_head; /* owed messages waiting for a free slot */
    ipc_owed_t         *pending_tail;
    uint32_t            replies_owed;     /* reserved replies not yet in the ring */
    ipc_reply_request_fn reply_requests;  /* the request types answered with reserved
                                           * replies, whose senders are bounded; NULL
                                           * for an ordinary endpoint */
    list_t              grants;           /* NOTIFICATION only: granted contexts */
    uint32_t            grant_count;
} ipc_endpoint_t;
```

`id`, `in_use` and the owner live in
`idtable_header_t`, which must be the first member.  The `event` field holds an
embedded `sched_event_t`
whose `wait_list` can hold multiple blocked receiver threads.  `poll_struct`
is allocated lazily when the first select set targets this endpoint.

The endpoint and select tables are both id-addressed, owner-scoped object
tables: they grow out of kmem, skip live ids when the id counter wraps, are
bounded per owning context (`IPC_ENDPOINT_PER_CONTEXT_MAX`,
`IPC_SELECT_PER_CONTEXT_MAX`) so one context cannot starve every other, and are
released wholesale when a context dies.  Both are built on the shared
`idtable_t`; the obligations it encodes are in
[Kernel Object Tables](35-kernel-object-tables.md).

#### IPC Receive Variants

**`ipc_recv_for(ctx, ep, out)`** — non-blocking.  Returns `IPC_OK` if a message
is available, otherwise `IPC_EMPTY`.  It deliberately does NOT register a waiter:
on SMP a sender would otherwise "wake" a thread that never blocked, turning a
still-running thread back into READY on another CPU.  Pinned by test W1
(`tests/unit/test_ipc.c`).

**`ipc_recv_blocking_for(ctx, ep, out)`** — true blocking.  On `IPC_EMPTY`
calls `sched_event_wait(&ep->event, 0)` to park the thread.  Returns when a
sender wakes the thread; a wake that finds the queue empty returns `IPC_EMPTY`,
and an endpoint destroyed during the wait returns `IPC_ERR_PEER_GONE`.  Used by
all WASM blocking receive host functions and by `IPC_CALL`.

#### Send and Wake

`ipc_send_from` enqueues the message, calls `sched_event_wake_one(&ep->event, ...)`,
then calls `poll_notify(ep->poll_struct, POLL_EV_IN, ep->header.id)` to push a
readiness notification to any registered select sets.

`ipc_notify_from` pushes the same readiness notification, whoever raises the
endpoint: its owner, the kernel, or a granted context.  A select set may
watch a notification endpoint — `ipc_select_add` accepts any endpoint that
resolves — and without the push the set would stay parked while notifications
piled up behind it.  It raises no direct wake, because nothing can block on a
notification endpoint: both blocking waits require a MESSAGE endpoint, and
`ipc_wait_for` polls.  Both are held under `ep->lock`, so the notify cannot race
`ipc_endpoints_release_owner` freeing the hub.

#### Notify Grants: Peer Doorbells

> **Status: implemented** (#1062): grants, the take, the guest host calls and
> the native hooks, the event loops' doorbell slots (doc 32 §50/§51), and the
> net-stack TX doorbell below. Users:
> [Completion Channels](33-completion-ports.md).

A **doorbell** tells a peer "look at the memory we share". The state lives in
the shared memory (a ring's indices), never in the doorbell. So a doorbell
carries no payload, it coalesces, and it is never refused. A producer whose
doorbell is refused has published data its consumer was not told of, and has
no event that says when to ring again. That rules out a message send, which a
full queue refuses with `WASMOS_FULL`.

A notification endpoint has the right shape. Its counter saturates rather
than refuses, and it wakes a select set (`poll_notify`). Raising it is
reserved to its owner and the kernel, and a **notify grant** lets the owner
admit one more **context**.

- **The ring is `ipc_notify`.** `ipc_notify_from` accepts the owner, the
  kernel, or a granted context, and otherwise refuses with `IPC_ERR_PERM`. It
  raises the saturating counter and signals the poll hub, whoever rings. A
  ring allocates nothing and is refused only for permission, never for room.
- **One bit.** The consumer cares only whether the counter is zero. N rings
  between two takes read as one: "something changed; scan".
- **Per context, not per object.** One grant covers every object the grantee
  shares with the owner. Granting again changes nothing.
- **Lifetime.** The owner may revoke a grant. A grant also ends with its
  endpoint, and when the grantee context is released. A service that only
  needs a grant for the life of its client never revokes it: the kernel drops
  it when the client ends.
- **No kernel principal beyond `IPC_CONTEXT_KERNEL`.** The kernel passes the
  owner check, so a kernel producer (kmsg, IRQ delivery) needs no grant to ring
  a subscriber's notification endpoint.
- **Grants of the owner or the kernel are no-ops.** Both may ring already, so
  a grant naming an endpoint of either records nothing and returns `IPC_OK`.

**Naming the grantee and checking it is alive.** A grant names the grantee by
an endpoint it owns (`grantee_endpoint`) and records that endpoint's owner
context. The IPC layer judges liveness the only way it can without the process
table: a context is alive while one of its endpoints exists.
`g_endpoint_table_lock` and `g_process_table_lock` are parallel roots and are
never nested (`docs/LOCK_HIERARCHY.md`). A context's endpoints are released
together, by `ipc_endpoints_release_owner`, in one pass under
`g_endpoint_table_lock`. A grant can therefore race the grantee's release, and
the grant closes that race the way `ipc_endpoint_note_contact` does
(`ipc.c`):

1. Look up `grantee_endpoint` and read its owner context. NOENT if it is gone.
2. Insert the context into the notification endpoint's grant list, under that
   endpoint's lock. Drop the lock.
3. Look up `grantee_endpoint` again. If it still exists, the grantee's release
   has not run, and when it runs it holds the table lock for its whole pass,
   which includes dropping this grant. If it is gone, the release ran between
   steps 1 and 3 and may have missed the insertion. So re-acquire the
   notification endpoint, remove the context's entry, and return
   `IPC_ERR_NOENT`.

At no point are two endpoint locks held. The host test seam
`g_ipc_test_after_grant_insert` mirrors `g_ipc_test_after_contact_insert`, so
the window is driven in `tests/unit/test_ipc.c`.

**Consuming.** The owner takes the bit with `ipc_notification_take`: under the
endpoint's lock it returns the counter and zeroes it. A select set reports the
endpoint ready while the counter is non-zero. That is level-triggered, as for
messages, so a consumer that does not take is woken again at once. The order
is:

1. wait;
2. take;
3. scan every shared object the doorbell covers and act on it;
4. go back to 1.

A ring after the take raises the bit again, so nothing published after the
scan began is lost. The kernel's `ipc_wait_for`, which decrements by one, keeps
its meaning for kernel callers.

**Rescanning without a ring.** A consumer that leaves work behind on purpose
(it paces itself and stops draining with records left) rings its own endpoint,
which an owner may always do, when it is ready to continue. Its next wait then
returns at once.

**Grant storage and quota.** Each notification endpoint keeps its grantee
contexts in a growable `list_t` (`grants`, `grant_count`) under its lock,
allocated on the first grant. The list holds at most
`IPC_NOTIFY_GRANTS_PER_ENDPOINT_MAX` (1024) entries, a quota against a runaway
owner like `IPC_ENDPOINT_PER_CONTEXT_MAX`, not a table size. A ring checks the
caller against the list: a short walk inside the lock the ring takes anyway.
`ipc_endpoints_release_owner(ctx)` frees the lists of `ctx`'s own endpoints. In
the same pass, which visits every surviving endpoint to drop dead contacts
(`ipc_endpoints_drop_dead_peers_locked`), it removes `ctx` from every list. A
grant records no contact and owes no hangup.

**Cost and abuse.** A grantee may ring in a loop. That costs the owner wakeups
and scans, never memory or queue space, which is no worse than flooding a
message endpoint today. A grantee cannot read, revoke or pass on its grant.

**Kernel API (`ipc.h`):**

```c
/* Owner of notification endpoint `endpoint` lets the context that owns
 * `grantee_endpoint` raise it (ipc_notify_from). Idempotent. IPC_OK;
 * IPC_ERR_PERM (caller does not own `endpoint`); IPC_ERR_UNSUPPORTED (a message
 * endpoint); IPC_ERR_NOENT (unknown endpoint, or a grantee endpoint that is
 * gone, also when it went during the grant); IPC_ERR_FULL (quota, or the list
 * cannot grow). */
int ipc_notify_grant(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_endpoint);
/* Owner-only; idempotent. The grantee is named by context (the hangup's arg1),
 * because its endpoints may already be gone. IPC_OK, IPC_ERR_PERM,
 * IPC_ERR_NOENT, IPC_ERR_UNSUPPORTED. */
int ipc_notify_revoke(uint32_t owner_context_id, uint32_t endpoint, uint32_t grantee_context);
/* Owner-only, non-blocking: *out_count = the counter, which is zeroed.
 * IPC_ERR_INVALID for a NULL out_count. */
int ipc_notification_take(uint32_t owner_context_id, uint32_t endpoint, uint32_t* out_count);
/* Permission: the owner, IPC_CONTEXT_KERNEL, or a granted context. */
int ipc_notify_from(uint32_t sender_context_id, uint32_t endpoint);
```

**Guest exposure** (`abi/hostcalls.yaml`). `ipc_create_endpoint` makes
message endpoints only, so a guest creates and consumes a doorbell through
four host calls; their contracts are the IDL's doc strings:

| Host call | Returns |
|---|---|
| `ipc_notification_create(out)` | status; the new notification endpoint, owned by the caller and counted in its endpoint quota, written to `out` |
| `ipc_notify_grant(endpoint, grantee_endpoint)` | status; `WASMOS_DENIED`, `WASMOS_UNSUPPORTED`, `WASMOS_NOENT`, `WASMOS_FULL` as for `ipc_notify_grant` |
| `ipc_notify_revoke(endpoint, grantee_context)` | status; 0 also when there was no grant |
| `ipc_notification_take(endpoint)` | the count it cleared, saturated at `0x7FFFFFFF`, or a negative code |
| `ipc_notify(endpoint)` | status; raises an endpoint the caller owns or holds a grant on |

Consuming through the select set alone was not taken. A set that cleared what it
reported would give the wait a side effect on one endpoint kind only, and a
second waiter on the set would lose the bit.

**Native.** `wasmos_driver_api_t` (`src/drivers/include/wasmos_native_driver.h`)
ends with the hooks `ipc_notify`, `ipc_notification_create`,
`ipc_notify_grant`, `ipc_notify_revoke` and `ipc_notification_take`, appended
at `WASMOS_NATIVE_ABI_VERSION` 20; the take returns the cleared count,
saturated at `INT32_MAX`, or a negative code. Ring 3 reaches them through
`abi/syscalls.yaml` (system calls 56–59, and 5 for `ipc_notify`). Ring 0
implements them in `native_driver.c`; ring 3 implements them in
`syscall_native.c` and `src/libsys/native/native_start.c`. The table has no
context-keyed `xfer_buffer_lent_borrow_context` yet; completion channels add it
(doc 33). The table's `ipc_wait` hook is `ipc_endpoint_wait_for` on a message
endpoint, not the kernel's notification-counter `ipc_wait`: a notification
endpoint is waited on through a select set and read with the take.

**Memory ordering.** The producer stores its data, then its ring index (a
release store), then rings. The ring runs under the endpoint's lock, and the
consumer's take acquires it. So on x86_64 (TSO, locked instructions) and
aarch64 (store-release unlock, load-acquire lock), every store the producer
made before the ring is visible to the consumer's scan after the take. That
includes user-mode stores before the system call: a store-release orders every
earlier access of the CPU in program order across the exception boundary, and a
thread that migrates between store and ring passes a fully ordered context
switch. WASM guest atomics are sequentially consistent, and their fences are
deleted at link time (doc 06). The ring is an import call, and the compiler
does not move stores to escaped memory across it.

**Use: net-stack TX doorbells** ([Networking](22-networking-virtio-net-and-stack.md),
"Doorbells and wakeups"). net-stack owns one TX
doorbell endpoint and watches it
beside its three message endpoints (four of `IPC_SELECT_EPS_MAX`'s eight).
- **Grant.** On every `NET_IPC_SOCKET_OPEN` and `NET_IPC_ACCEPT` it grants
  `request->source`; repeat grants are no-ops. It returns the doorbell endpoint
  in the reply (`arg1`).
- **Revocation.** It never revokes: the kernel drops a grant when its client
  ends, and net-stack has no hangup handling to add.
- **Client side.** A client rings after each write to a TX ring.
- **Wake.** On every turn of its main loop net-stack takes the bit and, when
  it was rung, drains every open socket whose TX ring holds bytes. It compares its private `read` shadow against the
  validated peer `write` (`wasmos/ringbuf.h`, #1083).

The scan is O(open sockets) per wake, and a client can force rescans by ringing
in a loop. That costs net-stack CPU only, as flooding does today. Per-grant
badges, which report *which* object to look at, are the later option if
profiling shows the scan matters.

#### Peer Hangup

A hangup is one case of an **owed kernel message** (`ipc_owed_t`): a message
whose record is allocated when the obligation arises, so delivering it needs no
memory and no queue space. The [watched-spawn](#watched-spawn) events,
[reserved replies](#reserved-replies), borrow offers and the kernel's own
requests to services (`ipc_kernel_send_owed`,
[Deferred Path Reads](#deferred-path-reads)) are the others.

When a process is reaped, `ipc_endpoints_release_owner` sends
`WASMOS_IPC_HANGUP` to every endpoint that process's endpoints had sent to:
`arg0` names the endpoint that was the peer, `arg1` the context that ended. It
is how a service releases what it held for a client (a working directory, a
socket, a window) without subscribing to anything — the client's own sends are
the registration. A context that may never send at all is covered by
`ipc_context_watch(context, destination)`, which a kernel-side requester
registers when it has a service create state on that context's behalf; its
hangup carries `IPC_ENDPOINT_NONE` in `arg0`.

The contract a receiver relies on:

- **Only the kernel sends it.** `ipc_send_from` refuses the type from a guest
  context with `IPC_ERR_PERM`.
- **It is never refused or lost to a full queue.** Each hangup's record is
  allocated when it becomes owed (`ipc_owed_t`), so delivery needs no memory.
  The ring holds `IPC_QUEUE_SLOTS = IPC_QUEUE_DEPTH + 1` messages and the slot
  past the ordinary depth is filled only by owed messages; further ones wait on the
  endpoint's pending list and move into the ring as receives free slots.
- **It arrives after everything queued before it**, so a client's last requests
  are served before its state is released.
- **One context may arrive more than once**, once per endpoint of it that was a
  peer plus once per watch, so releasing must be idempotent.

An endpoint's destination list has no fixed size: it holds one record per
destination that is still alive. Each release drops, from every surviving
endpoint, the records naming the endpoints it released, so a server that has
replied to thousands of clients over its life carries records only for the ones
it serves now. Only a record that cannot be allocated leaves a peer untold, and
the reap reports that on the serial console.

A server that ends before it ever sends to a client owes the client nothing by
that rule, so a caller about to wait for an answer registers an **await**:
`ipc_peer_await(caller_context, waiter, awaited)` (host call `ipc_peer_await`) records that the
end of whoever owns `awaited` now is owed to `waiter`, as a hangup naming
`awaited` in `arg0`. It is one record per (waiter, awaited endpoint) pair: a
waiter may await any number of servers at once and hears of each one's end;
registering a pair that is already held changes nothing, so registering before
every request accumulates nothing; and the record is dropped when either side
ends. The records live on a list that grows with the live pairs, as the
destination lists do. An `awaited` with no live owner is refused with
`IPC_ERR_NOENT`, since its answer cannot come. The synchronous calls of every
guest runtime register one before they send, and so does every IPC-future send
of the libsys event loops ([doc 32 §51](32-coroutines-futures-promises.md));
the `IPC_CALL` system call does not.

An endpoint an event loop serves (`wasmos_sys_event_loop_t`,
`wasmos_sys_native_event_loop_t`, the AssemblyScript `EventLoop`) never has a
hangup discarded by the loop's dispatch. A hangup first releases every pending
intent whose request went to the endpoint named in `arg0`, running each
intent's reject callback with `WASMOS_PEER_GONE` (an IPC future is rejected
with that code), and is then dispatched like any other message: to a
`WASMOS_IPC_HANGUP` handler if one is registered, otherwise to the default
handler. A service therefore still releases a client's state from its hangup
handler, and a client needs no handler for a server's end while every request
it waits on is an intent.

#### Reserved Replies

A kernel-resident server answers its clients with **reserved replies**: owed
messages, delivered with the hangup guarantee. A send is never blocked, so an
ordinary reply to a client whose endpoint is momentarily full is refused with
`IPC_ERR_FULL` -- a READDIR's stream frames fill an endpoint in one burst -- and
a client waiting for that answer with no deadline waits forever. A server that
serves every process cannot block on one client to retry, and a reply it kept
to resend later would be a table it polls. The kernel already has a message
that cannot be refused or lost: the owed message, whose record is allocated
when the obligation arises.

The process manager answers this way on its `proc` endpoint and on its sysfs
owner endpoint (`process_manager_reply.c`, `pm_reply_*`):

- **Reserved when the request is taken.** Before running a handler, the run loop
  reserves the reply with `ipc_reply_reserve(destination = the request's source,
  source = the PM endpoint, request_id)`. The handler answers with
  `ipc_reply_post`, which supplies the type and the four arguments; the
  `request_id` is the request's, recorded at the reservation. The reply then
  goes into the client's ring when it has room -- the slot past
  `IPC_QUEUE_DEPTH` included -- or onto its pending list, from which receives
  move it into the ring, behind everything queued before it.
- **Carried by a deferred answer.** A request answered later -- a path read
  ("Deferred Path Reads"), a synchronous spawn waiting for the child's READY
  (`g_pm.spawn`), a `PROC_IPC_WAIT` on a live child (`g_pm.waits`) -- takes the
  reservation into the record that answers it. A record dropped without an
  answer, because the requester ended or its endpoint changed owner, cancels it
  (`ipc_owed_cancel`).
- **No reservation, no request.** If the record cannot be allocated, the
  request is not performed: the run loop answers it with an ordinary send of
  `PROC_IPC_ERROR` / `SVC_IPC_ERROR` (`SYSFS_IPC_ERROR` on the sysfs owner
  endpoint) carrying `WASMOS_ERR_PROC_PM_REPLY_RESERVE`, which says nothing
  happened and the request may be repeated. Only that answer can still meet a
  full queue; the refusal is then counted on the client's endpoint (`lsipc`)
  and the PM logs it. `PROC_IPC_NOTIFY_READY` is the one exception: its sender
  does not wait for the ack, and a child refused readiness would leave its
  spawner waiting, so it is performed without a reservation and acked with an
  ordinary send, which a full queue may refuse. A request whose source is no longer a live message
  endpoint has nobody to answer and is handled with no reservation, its answer
  an ordinary send as before.
- **The bound.** Every message endpoint counts the replies reserved for it that
  have not entered its ring (`replies_owed`): a reservation adds one; the reply
  entering the ring, at once or from the pending list, and a cancelled
  reservation take it away. A reply the server still holds -- a path read, a
  synchronous spawn, a `PROC_IPC_WAIT` -- counts until it is posted. A server
  endpoint marked with `ipc_endpoint_reserve_replies` names the types it
  answers (`ipc_reply_request_fn`) and admits a request of one only from a
  source endpoint owed fewer than `IPC_REPLIES_OWED_MAX` (32) replies. Past
  that, `ipc_send_from` refuses the request with `IPC_ERR_FULL` and records the
  refusal on the server endpoint, as it does for a full queue. Anything else
  sent to the server -- a reply to a request of the server's own, a notice such
  as `WASMOS_IPC_SHUTDOWN_DONE` -- is not a request and is admitted, so the
  bound never costs the server an answer it waits for. Requests admitted before
  the bound was reached can still be queued at the server, at most
  `IPC_QUEUE_DEPTH` of them, so one source endpoint holds at most
  `IPC_REPLIES_OWED_MAX + IPC_QUEUE_DEPTH - 1` reply records, and a context at
  most `IPC_ENDPOINT_PER_CONTEXT_MAX` times that. Kernel senders are not
  checked.
- **Leaving the bound.** A sender drops below the bound as its posted replies
  reach its ring -- it drains its endpoint -- and as the server answers the
  requests it holds; draining does not release a reply the server has not
  posted. A client with `IPC_REPLIES_OWED_MAX` later-answered requests
  outstanding on one endpoint (waits on children that have not exited, say) is
  refused there until one is answered, and asks from another endpoint of its
  own, which has a bound of its own. The answers to requests a client does not
  wait for -- `PROC_IPC_NOTIFY_READY`'s ack, a fire-and-forget registration's
  -- are reserved replies too: they stay kernel records until the client drains
  its endpoint or the endpoint is destroyed, and count toward the bound
  meanwhile.

The bound is enforced at the client's send because the server cannot enforce it
at its receive: an endpoint is a FIFO, so a server that stopped taking from one
source would stall every client queued behind it, and one that took the request
and discarded it would drop it unseen. A refusal at the send costs the server
nothing, keeps it serving everyone else, and tells the flooding client at once,
with the code it already handles for a full server queue; nothing spins and
nothing is dropped unseen. A reply's record is never refused for the bound once
its request was admitted. Hangups and the watched-spawn events are owed messages
too but are not counted: they are bounded by the live contacts and the live
children.

A reserved reply records no hangup contact from the server endpoint to the
client, as an ordinary send does: the process manager does not end, so the
record would never be used.

#### IPC Result Codes

Each code names one failure, and the values are the generated transport axis
(`abi/errors.yaml`); `ipc.h` static-asserts the correspondence.

| Code                  | Value | Axis                 | Meaning                                                  |
|-----------------------|-------|----------------------|----------------------------------------------------------|
| `IPC_OK`              | 0     | `WASMOS_OK`          | Success                                                  |
| `IPC_EMPTY`           | 1     | —                    | Nothing queued / no signal pending; not an error         |
| `IPC_ERR_INVALID`     | -1    | `WASMOS_INVAL`       | Malformed argument: NULL pointer, zero count             |
| `IPC_ERR_PERM`        | -2    | `WASMOS_DENIED`      | Caller does not own the endpoint or select set it named  |
| `IPC_ERR_FULL`        | -3    | `WASMOS_FULL`        | Resource exhausted: queue, table, watch slots, or the replies a server may owe the sender |
| `IPC_ERR_NOENT`       | -4    | `WASMOS_NOENT`       | No such endpoint or select set                           |
| `IPC_ERR_TIMEOUT`     | -5    | `WASMOS_TIMEOUT`     | A bounded wait reached its deadline                      |
| `IPC_ERR_UNSUPPORTED` | -7    | `WASMOS_UNSUPPORTED` | Wrong endpoint type for the operation                    |
| `IPC_ERR_PEER_GONE`   | -8    | `WASMOS_PEER_GONE`   | Endpoint destroyed while the caller waited on it         |

`IPC_EMPTY` has no axis counterpart: the axis is negative-on-error and has no
"nothing was waiting" value.

The distinction between `INVALID`, `NOENT` and `UNSUPPORTED` is what tells a
caller whether to fix its own code, re-resolve the endpoint, or stop using that
operation on that endpoint kind. `PEER_GONE` is separate again: the handle was
valid when the caller blocked. `serial.c` relies on exactly this, dropping its
remote link on `NOENT`/`PEER_GONE`/`UNSUPPORTED`/`PERM` while treating `FULL`
as transient.

Which code each entry point returns for each precondition is enforced as a
table in `tests/unit/test_ipc.c` (`test_error_code_contract`), covering every
reachable return of every public function. A change that returns a different
code fails there by name, so the mapping is a contract rather than a
convention.

#### `ipc_message_t`

```c
typedef struct {
    uint32_t type;        // opcode
    uint32_t source;      // sender's reply endpoint
    uint32_t destination; // target endpoint
    uint32_t request_id;  // correlation token
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} ipc_message_t;
```

---

### Vring Bulk Transport (core and device backend implemented)

The FIFO message queue above copies a fixed-size `ipc_message_t` and is the
right tool for small **control** messages. It is a poor fit for **bulk or
streaming** payloads (network packets, disk blocks, audio frames, compositor
damage) where copying bytes through a bounded 32-deep queue is the bottleneck.

For those, the transport is a **virtqueue-style ring (vring)**: a shared
ring of descriptors that reference buffers in a shared pool, so producer and
consumer pass *ownership of buffers* rather than copying data. This is a
**complement** to message IPC, not a replacement — control stays on message
endpoints; bulk data moves over a vring.

The same ring mechanics serve both device transport and permanent
service↔service channels, so the design factors into a transport-neutral core
plus two backends:

- **vring core** — descriptor table + avail/used index management, batching,
  and memory barriers. Pure logic over `(region, notify_fn)`, with no device or
  transport knowledge. Lives in a `libsys` library that both drivers and
  services link (keeps the kernel out of the data path — the point of
  zero-copy).
- **PCI/MMIO backend** — real virtio devices; ring memory is a pinned physical
  region (see [DMA Transfers → Driver-Owned DMA Regions](12-dma-transfers.md)),
  the doorbell is the device notify register, and completion arrives by IRQ.
- **transfer-buffer/IPC backend** — service↔service; the ring and buffer pool are a lent
  region mapped into both peers, the doorbell is a `NOTIFICATION` endpoint the
  CONSUMER owns, raised by the producer under a notify grant and watched by the
  consumer's select set ([Notify Grants](#notify-grants-peer-doorbells)), and
  there is no device, IRQ, or physical address. Being CPU-coherent, this is strictly simpler than the device case.

Two properties differ from stock virtio, which assumes a *trusted* driver
talking to a device, and must be treated as first-class here:

- **Mutual distrust → consumer-side validation.** A buggy or malicious producer
  can write any offset/length into the ring, so the consumer must bounds-check
  every descriptor against the region size on each consume. The isolation trick:
  the kernel maps *exactly* the shared region and nothing else, so a bad
  descriptor can at worst fault within that region and only harms the two
  participants — it cannot reach either peer's private memory. For device
  vrings the same bounds are enforced by `capability_dma_range_allowed` plus the
  low-2GB clamp.
- **Teardown / revocation.** If a peer dies mid-stream the region must be
  reclaimed and the other side notified; this rides on the borrow/unborrow
  lifecycle, which must be solid before bulk service channels are built on it.

The transport-neutral vring core is implemented as a header-only libsys library,
`src/libsys/wasm/include/wasmos/vring.h`: the legacy split-virtqueue layout
(descriptor table + avail/used rings), descriptor alloc/free, publish/kick, and
used-ring consumption with consumer-side bounds validation, all as pure logic
over a caller-provided region and a `notify` callback — no device/PCI/IPC
knowledge. It is covered by `tests/unit/test_vring.c` (host unit test). The PCI
backend is in the virtio drivers (`virtio-net`, `virtio-gpu`, `virtio-input`,
`virtio-rng`, `virtio-serial`), which lay out their queues with it. The service
backend remains future work and requires proven grant/revoke teardown. See
[Networking](22-networking-virtio-net-and-stack.md).

---

### Poll-Hub: Push-Model Select

Source: `src/kernel/include/poll.h`, `src/kernel/poll.c`

The poll hub attaches a `poll_struct_t` to each IPC endpoint and pushes
readiness notifications directly to registered select sets, so a send does not
scan the select table.

```c
typedef struct poll_watcher {
    struct ipc_select  *sel;
    struct poll_watcher *next;
} poll_watcher_t;

typedef struct {
    poll_watcher_t *watchers[POLL_EV_MAX];  /* per event kind; POLL_EV_IN is the only one */
} poll_struct_t;
```

`POLL_EV_IN` (data or a notification ready) is the only event kind; IPC raises it
on every send and notification.

`poll_notify(ps, ev, ep_id)` walks `ps->watchers[ev]` and calls
`ipc_select_signal(sel, ep_id)` on each registered select set — O(watchers per
endpoint), typically O(1).

`poll_struct_t` is allocated lazily when the first `ipc_select_add` targets an
endpoint and stored in `ep->poll_struct`.

---

### Select-Set API

Source: `src/kernel/ipc.c`, `src/kernel/include/ipc.h`

Select sets allow a thread to block on any of up to `IPC_SELECT_EPS_MAX = 8`
endpoints simultaneously.

```c
typedef struct ipc_select {
    idtable_header_t header;     /* id, owner_context_id, in_use */
    sched_event_t    event;      /* supports N waiters */
    uint32_t         ready_ep;   /* wake hint: an endpoint that signalled */
    uint32_t         ep_ids[IPC_SELECT_EPS_MAX];
    uint32_t         ep_count;
    uint32_t         scan_cursor; /* where the next scan starts */
} ipc_select_t;
```

There is no per-set `ksync_spinlock_t`.  `ready_ep` is protected by `event.lock`, so
that a signal cannot slip between `ipc_select_wait`'s "check `ready_ep`" and its
"add to `wait_list`" — a second lock made that window reachable.  `id`,
`in_use` and the owner live in `idtable_header_t` (an
[object table](35-kernel-object-tables.md)); the set's id is not its array
index.

**Kernel API:**

| Function                              | Description                                              |
|---------------------------------------|----------------------------------------------------------|
| `ipc_select_create(owner_ctx, out_id)`                     | Allocate a select set                              |
| `ipc_select_add(sel_id, ep_id, owner_ctx)`                 | Register endpoint; lazily creates `ep->poll_struct` |
| `ipc_select_wait(sel_id, owner_ctx, out_ep_id, timeout_ms)` | Block until a registered endpoint has a message; `IPC_EMPTY` on timeout |
| `ipc_select_listen(owner_ctx, eps, count, out_id)`         | Create a set and add `count` endpoints             |
| `ipc_select_recv(sel_id, owner_ctx, out_ep, out_msg, timeout_ms)` | Wait, then receive from the ready endpoint  |
| `ipc_select_destroy(sel_id, owner_ctx)`                    | Unregister from all endpoint `poll_struct` lists; free |
| `ipc_select_signal(sel, ep_id)`                            | Called by `poll_notify`; wakes waiter, sets `ready_ep` |

`ipc_select_wait` calls `sched_event_wait(&sel->event, timeout_ms)`; 0 waits
without a deadline.  When a sender
fires `poll_notify`, `ipc_select_signal` calls `sched_event_wake_one(&sel->event)`.

A set is level-triggered: `ipc_select_wait` reports an endpoint only when a
scan of the watched queues finds it non-empty. `ready_ep` is a wake hint, never
an answer. Every set watching an endpoint latches on every send, so when one
endpoint sits in two sets and its message is drained through one, the other's
latch names an empty endpoint; the wait consumes such a latch and scans again
rather than reporting it, and returns `IPC_EMPTY` after a wake that finds
nothing queued.

A wait therefore ends only for a queued message, a raised doorbell, or its
deadline. Work a service queues for itself -- a retry, a deferred step, a
request parked until a dependency appears -- becomes due with no message, so
it bounds the wait as a timer of the loop or the wait's timeout; a service
that parks untimed with such work pending depends on a wake that never comes.

**WASM host functions (`wasmos/api.h`):**

```c
extern int32_t wasmos_ipc_select_create(void)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_create");
extern int32_t wasmos_ipc_select_add(int32_t select_id, int32_t endpoint_id)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_add");
extern int32_t wasmos_ipc_select_wait(int32_t select_id)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_wait");
extern int32_t wasmos_ipc_select_wait_timeout(int32_t select_id, int32_t timeout_ms)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_wait_timeout");
extern int32_t wasmos_ipc_select_destroy(int32_t select_id)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_destroy");
extern int32_t wasmos_ipc_select_wait_recv(int32_t select_id, int32_t endpoint,
                                           wasmos_ipc_message_t* out, int32_t len,
                                           int32_t timeout_ms)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_wait_recv");
```

`ipc_select_wait_recv` is the wait followed by a non-blocking batch receive
from `endpoint` alone, in one host call: the wait is the set's (any watched
endpoint wakes it), the receive is not. It returns the count received, 0 when
`endpoint` was empty after the wake (another endpoint of the set is ready and
keeps its messages), or `WASMOS_TIMEOUT` (`abi/hostcalls.yaml`). The libsys
event loop parks with it.

Any other negative return -- a failed wait, or `endpoint` destroyed after it
joined the set -- says nothing about the set's other endpoints. A caller that
rotates the endpoint it names follows such a return with non-blocking takes
from every endpoint of the set, passing over the failed one; naming the same
endpoint again fails again at once and the other endpoints' messages are never
taken (`loop_park`, `src/shared/libsys/event_loop.c`).

**Single-endpoint blocking receive:**

```c
extern int32_t wasmos_ipc_select_one(int32_t endpoint)
    WASMOS_WASM_IMPORT("wasmos", "ipc_select_one");   /* alias: ipc_recv */
```

**Non-blocking drain (returns 0 on empty):**

```c
extern int32_t wasmos_ipc_drain(int32_t endpoint)
    WASMOS_WASM_IMPORT("wasmos", "ipc_drain");        /* alias: ipc_try_recv */
```

`wasmos_ipc_select_one` blocks the calling WASM thread via
`ipc_recv_blocking_for`.  `wasmos_ipc_drain` calls `ipc_recv_for` and returns
0 on `IPC_EMPTY` — never blocking.

Both record the message as the context's last-received message and return only
a status; its fields are read afterwards, one `ipc_last_field` host call each.
They serve a receive that discards what it takes (a parked loop, a doorbell
endpoint). A receive that reads the message takes it whole:

**Whole-message receive (#671):**

```c
extern int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out,
                                        int32_t len)
    WASMOS_WASM_IMPORT("wasmos", "ipc_recv_messages");
extern int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out,
                                            int32_t len)
    WASMOS_WASM_IMPORT("wasmos", "ipc_try_recv_messages");
extern int32_t wasmos_ipc_last_message(wasmos_ipc_message_t* out)
    WASMOS_WASM_IMPORT("wasmos", "ipc_last_message");
```

- The guest layout is `wasmos_ipc_message_t` (`src/libc/include/wasmos/api.h`):
  eight `int32` words, 32 bytes — `type`, `request_id`, `arg0`..`arg3`,
  `source`, `destination`. The kernel writes it from `ipc_message_t` through
  `ipc_guest_message_write` (`src/kernel/include/ipc_guest_message.h`).
- `len` is the array's size in bytes and must be a positive multiple of 32;
  anything else is `WASMOS_INVAL` with nothing dequeued, never a truncated
  message. The extent is the IDL's declared `out` window, so the generated
  dispatch refuses one overlapping a read-only borrow window before the body runs.
- `ipc_recv_messages` blocks until the first message is queued, exactly as
  `ipc_select_one` does, then takes whatever else is already queued without
  blocking, up to capacity, in queue order. `ipc_try_recv_messages` never
  blocks and returns 0 on an empty queue. Both return the count written; what
  does not fit stays queued.
- The last message written is the context's last-received message, so
  `ipc_last_field` and `ipc_last_message` agree with the array.
- `ipc_last_message` copies the message the last `ipc_select_one`,
  `ipc_drain` or batch receive dequeued, one host call where `ipc_last_field`
  takes eight; `WASMOS_NOENT` before the context's first receive. A select-set
  wait dequeues nothing and leaves it unchanged.
- The destination array is resolved before the receive blocks, so a bad range
  dequeues nothing. Linear memory never relocates (doc 31
  §15), so the pointer stays valid across the block, but what maps the range can
  change: another WARP thread of the caller may map a read-only window over it
  while the caller waits. The WARP body checks the range again after the wait;
  refused then, the call returns `WASMOS_ERR_KERNEL_BAD_POINTER` with the first
  message dequeued and left as the last-received message.

The C wrappers (`src/libc/include/wasmos/ipc.h`) are
`wasmos_ipc_recv_message` / `wasmos_ipc_try_recv_message` for one message and
`wasmos_ipc_recv_batch` / `wasmos_ipc_try_recv_batch` for an array counted in
messages; `wasmos_ipc_message_read_last` is `ipc_last_message`. A receive costs
one host call however many fields its reader uses, and under WARP ring 3 every
host call is a system call.

---

### Futex Primitive

Source: `src/kernel/futex.c`, `src/kernel/include/futex.h`

A futex provides a kernel parking lot for WASM userspace synchronization
primitives.  The kernel-side hash table has 16 buckets keyed by physical
address:

```c
#define FUTEX_TABLE_BITS 4
#define FUTEX_TABLE_SIZE (1u << FUTEX_TABLE_BITS)

typedef struct futex {
    uintptr_t     paddr;  /* physical address of the futex word */
    sched_event_t event;
    struct futex *next;
} futex_t;

static struct {
    ksync_spinlock_t lock;
    futex_t         *head;
} g_futex_table[FUTEX_TABLE_SIZE];
```

An entry is allocated on the first wait on its address and kept for the life of
the system.

**`futex_wait(uaddr, expected, timeout_ms, context_id)`**:
1. Translate `uaddr`, a linear-memory offset, to a physical address
   (`futex_uaddr_to_paddr`: bounds check against the context's
   `MEM_REGION_WASM_LINEAR` region, then its `phys_base` + offset).
2. Find or allocate a `futex_t` in the hash bucket.
3. If `*kaddr != expected`: return `0` immediately (caller re-checks).
4. `sched_event_wait(&ft->event, timeout_ms)` — parks the thread.
5. On wakeup: return `0`, or `IPC_ERR_TIMEOUT` past the deadline.

An address that does not translate is `IPC_ERR_INVALID`; an entry that cannot be
allocated is `IPC_ERR_FULL`.

**`futex_wake(uaddr, count, context_id)`**:
- Calls `sched_event_wake_one(&ft->event, ...)` up to `count` times and returns
  how many threads it woke.

**WASM host functions:**

```c
extern int32_t wasmos_futex_wait(int32_t addr, int32_t val, int32_t timeout_ms)
    WASMOS_WASM_IMPORT("wasmos", "futex_wait");
extern int32_t wasmos_futex_wake(int32_t addr, int32_t count)
    WASMOS_WASM_IMPORT("wasmos", "futex_wake");
```

`addr` is a WASM linear-memory offset, passed through to the kernel functions.

These two primitives allow WASM to implement any synchronization object
(mutex, semaphore, condvar) without kernel-side abstractions for each.

---

### IPC Opcode Space

Opcodes are allocated in contiguous ranges per subsystem. Values are scoped to
the endpoint that receives them, so two subsystems may share a range.

| Range         | Subsystem                                                       |
|---------------|-----------------------------------------------------------------|
| `0x100–0x1FF` | chardev                                                         |
| `0x200–0x2FF` | proc / process manager (spawn, wait, kill, service registry, spawn broker, DMA borrow); gfx on its own endpoint |
| `0x300–0x3FF` | block device                                                    |
| `0x400–0x4FF` | filesystem                                                      |
| `0x500–0x5FF` | serial                                                          |
| `0x600–0x6FF` | fbtext (framebuffer text)                                       |
| `0x700–0x7FF` | VT (virtual terminal)                                           |
| `0x800–0x8FF` | keyboard, mouse, RTC, virtio-serial                             |
| `0x900–0x9FF` | device-manager                                                  |
| `0xA00–0xAFF` | network driver (`NETDRV_IPC_*`); font service on its own endpoint |
| `0xB00–0xBFF` | net-stack service                                               |
| `0xC00–0xCFF` | hardware RNG                                                    |
| `0xD00–0xDFF` | PCI bus                                                         |
| `0xE00–0xEFF` | volume manager                                                  |
| `0xF00–0xFFF` | partition manager                                               |
| `0x1000–0x10FF` | supervisor                                                    |
| `0x1100–0x11FF` | display                                                       |
| `0x1200–0x12FF` | keyring                                                       |
| `0x1300–0x15FF` | audio, PCM, MIDI (one `0x100` block each)                     |
| `0x1600–0x16FF` | file chooser                                                  |
| `0x1700–0x17FF` | workbench                                                     |
| `0x1800–0x18FF` | application registry                                          |
| `0x1900–0x19FF` | sysfs                                                         |
| `0xFF00–0xFFFF` | system: IRQ/MSI events, shutdown, hangup, health              |

The opcodes are defined in `abi/opcodes.yaml`; the generated C enums reach
drivers and services through `src/drivers/include/wasmos_driver_abi.h`.

---

### Process Manager (`proc` Endpoint)

The process manager (PM) runs as a kernel-native C++ service.

Every request it answers is answered with a [reserved reply](#reserved-replies):
the reply is reserved when the run loop takes the request, so a client whose
endpoint is full when the answer is ready still receives it once it drains.
`WASMOS_IPC_SHUTDOWN_DONE` is not a request and is not answered, and a message
of a type the PM does not serve is dropped unanswered (a stray reply bounced
back would ping-pong with a peer that does the same).

A request handler returns 0 once it has answered or kept the reservation, or a
packed code, which the run loop sends as `PROC_IPC_ERROR` / `SVC_IPC_ERROR`
(`arg0` = request type, `arg1` = code; `process_manager.cpp`). A handler that
sends its own refusal returns 0: a non-zero return adds the run loop's error
as a second answer to the same `request_id`, with a different argument layout,
which the client can take for the reply to a later request reusing the id
(`pm_service_register_refuse`).

#### Opcode Table

| Opcode                          | Value   | Direction    | Description                           |
|---------------------------------|---------|--------------|---------------------------------------|
| `PROC_IPC_SPAWN`                | `0x200` | request      | Spawn by module index                 |
| `PROC_IPC_WAIT`                 | `0x201` | request      | Wait for child exit (status + reason) |
| `PROC_IPC_KILL`                 | `0x202` | request      | Kill child                            |
| `PROC_IPC_STATUS`               | `0x203` | request      | Query process state (incl. READY)     |
| `PROC_IPC_SPAWN_NAME`           | `0x204` | request      | Defined; the PM has no handler        |
| `PROC_IPC_MODULE_META_PATH`     | `0x207` | request      | Describe a boot module by path        |
| `PROC_IPC_SPAWN_CAPS_V2`        | `0x208` | request      | Spawn by index with a capability descriptor |
| `PROC_IPC_SPAWN_PATH`           | `0x209` | request      | Spawn by filesystem path              |
| `PROC_IPC_SPAWN_SYNC`           | `0x20B` | request      | Spawn by index; wait for NOTIFY_READY |
| `PROC_IPC_SPAWN_PATH_SYNC`      | `0x20E` | request      | SPAWN_PATH; wait for NOTIFY_READY     |
| `PROC_IPC_SUBSYSTEM_REGISTER_BROKER` | `0x210` | request | Register a spawn broker for a tag     |
| `PROC_IPC_EXEC_HANDLER_REGISTER` | `0x211` | request     | Register an executable-format handler |
| `PROC_IPC_MODULE_META_DESC`     | `0x212` | request      | Describe a boot module by index       |
| `PROC_IPC_SPAWN_WATCHED`        | `0x213` | request      | Spawn by path; spawner watches child  |
| `PROC_IPC_CHILD_READY`          | `0x214` | notification | Watched child latched READY (kernel)  |
| `PROC_IPC_CHILD_EXITED`         | `0x215` | notification | Watched child ended (kernel)          |
| `PROC_IPC_MODULE_META_FILE`     | `0x216` | request      | Describe the driver package at a path |
| `PROC_IPC_APP_ASSET`            | `0x217` | request      | An asset of a running process's package |
| `PROC_IPC_APP_VERIFY`           | `0x218` | request      | How far the kernel trusts the package at a path |
| `PROC_IPC_SIGNED_FILE_READ`     | `0x219` | request      | The verified payload of a signed file at a path |
| `PROC_IPC_NOTIFY_READY`         | `0x20C` | request      | Child signals it is ready; acked with RESP |
| `PROC_IPC_DMA_MAP_BORROW_REQ`   | `0x230` | request      | Map a borrow handle for DMA           |
| `PROC_IPC_DMA_SYNC_BORROW_REQ`  | `0x231` | request      | Sync a mapped borrow handle           |
| `PROC_IPC_DMA_UNMAP_BORROW_REQ` | `0x232` | request      | Unmap a borrow handle                 |
| `SVC_IPC_REGISTER_REQ`          | `0x220` | request      | Register a named service endpoint     |
| `SVC_IPC_LOOKUP_REQ`            | `0x221` | request      | Look up a named service endpoint      |
| `SVC_IPC_REGISTER_DESC_REQ`     | `0x222` | request      | Register by descriptor (name, flags, class) |
| `SVC_IPC_LOOKUP_CLASS_REQ`      | `0x223` | request      | Enumerate a class's providers         |
| `SVC_IPC_SUBSCRIBE_CLASS_REQ`   | `0x224` | request      | Watch a class for add/remove          |
| `SVC_IPC_UNREGISTER_CLASS_REQ`  | `0x225` | request      | Retire the sender's class registration |
| `SVC_IPC_SUBSCRIBE_NAME_REQ`    | `0x226` | request      | Watch one service name for binds      |
| `SVC_IPC_UNSUBSCRIBE_NAME_REQ`  | `0x227` | request      | Drop a name watch                     |
| `SVC_IPC_UNSUBSCRIBE_CLASS_REQ` | `0x228` | request      | Drop a class subscription             |
| `SVC_IPC_CLASS_EVENT`           | `0x2A4` | notification | A class provider appeared or went     |
| `SVC_IPC_NAME_EVENT`            | `0x2A9` | notification | A watched name was bound              |
| `PROC_IPC_RESP`                 | `0x280` | response     | Success response                      |
| `PROC_IPC_ERROR`                | `0x2FF` | response     | General PM error                      |

The table omits the per-request success replies of the registry
(`SVC_IPC_*_RESP`, `0x2A0–0x2A8`), `SVC_IPC_ERROR` (`0x2AF`), the DMA replies
(`0x2B0`, `0x2BF`) and the broker's `PROC_BROKER_IPC_SPAWN_PLAN_REQ`/`_RESP`/
`_ERROR` (`0x223`/`0x2A3`/`0x2E3`), which the PM sends to a broker endpoint. The
`PROC_IPC_DMA_*` requests are defined but have no handler in the PM; a driver
maps a borrow with the `dma_map_borrow`, `dma_sync_borrow` and
`dma_unmap_borrow` host calls.

#### Spawn Variants

**Async spawn** (`PROC_IPC_SPAWN_PATH` for regular apps): the PM loads and
spawns the app, then immediately responds with `PROC_IPC_RESP, arg0=child_pid,
arg1=app_flags`.  A spawner that waits for a regular app sends `PROC_IPC_WAIT`
(the CLI does neither: it spawns watched, doc 23 "Process Execution"); for a package
that requires an explicit READY (`wasmos_app_requires_explicit_ready`: a service or
driver whose subsystem gates readiness), and without `PROC_SPAWN_PATH_FLAG_DETACH`, the PM defers the
response until the child is ready (`pm_handle_notify_ready`, or
`pm_poll_sync_spawn` finding `child->ready` set).

**Ready-gated spawn** (`PROC_IPC_SPAWN_SYNC`, `PROC_IPC_SPAWN_PATH_SYNC`,
`PROC_IPC_SPAWN_CAPS_V2` with a timeout, and the deferred `PROC_IPC_SPAWN_PATH`
above, which has no deadline): the PM holds the request in its one spawn slot
(`g_pm.spawn`; a second is refused with `WASMOS_ERR_PROC_PM_BUSY`) until the
child settles. A `PROC_IPC_NOTIFY_READY` from the child is answered at once by
`pm_handle_notify_ready`; every other outcome is found by `pm_poll_sync_spawn`
once per PM dispatch, which judges in this order:

| Outcome                                   | Reply                                                                                  |
|-------------------------------------------|----------------------------------------------------------------------------------------|
| The child latched READY                   | `PROC_IPC_RESP`, `arg0 = child_pid`, `arg1 = app_flags`                                |
| The child is gone, a zombie, or exiting   | `PROC_IPC_ERROR`, `arg1 = WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY`, `arg2 = child_pid` |
| The deadline passes                       | `PROC_IPC_ERROR`, `arg1 = WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT`, `arg2 = child_pid`; the child runs on |

Both answer sites send the same `PROC_IPC_RESP`; `app_flags` is the package's
for `PROC_IPC_SPAWN_PATH` and 0 for the other three. READY latched without IPC
(the `proc_notify_ready` host call, `process_manager_on_child_ready`, an app's
first receive) is seen only by the poll, and a child that latched it is
answered READY even if it has ended since. A child already reaped when the
poll looks has left no record of whether it latched READY first and is
answered `DIED_BEFORE_READY`. `arg0` of either error is `PROC_IPC_SPAWN_SYNC`,
whichever request armed the slot; `arg2` names the child for a spawner that
waits on it or kills it. A timeout of 0 sets no deadline. An app (no explicit
READY) latches READY at its first IPC receive, so an app that ends without one
is `DIED_BEFORE_READY`.

`wasmos_proc_notify_ready()` is a direct kernel hostcall that sets
`proc->ready = 1` without sending an IPC.  `wasmos_sys_notify_ready()` (libsys)
sends `PROC_IPC_NOTIFY_READY` to the PM's `proc` endpoint and waits for the ack;
with `PROC_READY_FLAG_LIVENESS` in `arg1`, `arg0` names the endpoint liveness
probes go to.

#### Deferred Path Reads

Every request that names a package by path -- `PROC_IPC_SPAWN_PATH`,
`PROC_IPC_SPAWN_PATH_SYNC`, `PROC_IPC_SPAWN_WATCHED` without
`SPAWN_WATCH_FLAG_MODULE`, `PROC_IPC_MODULE_META_FILE`, `PROC_IPC_APP_VERIFY`
and `PROC_IPC_SIGNED_FILE_READ` -- is answered from a
path job (`pm_path_job_t`, `process_manager_internal.h`). The handler validates
the request, records what its answer needs and starts the read, then returns to
the run loop without replying; the PM serves other requests while the package
arrives.

- **The read is fs-manager's ordinary client protocol.** `FS_IPC_STAT_REQ` gives
  the size, `FS_IPC_OPEN_REQ` an fd, then `FS_IPC_READ_REQ`s of at most one
  transfer buffer each continue from the fd's position. Every step is sent from `fs_reply_endpoint` under a
  fresh request id, and `pm_path_jobs_step` drains that endpoint on each pass of
  the run loop and advances the job the answer belongs to.
- **Every request to fs-manager is an owed message.** The steps, the orphan
  table's CLOSEs and kernel init's `FSMGR_IPC_MOUNT_WAIT_REQ` go out with
  `ipc_kernel_send_owed`, a kernel-only send delivered as a hangup is
  ([Peer Hangup](#peer-hangup)): a full fs-manager queue never refuses one.
  `FSMGR_IPC_CLONE_CWD_REQ` alone is a plain send (below).
- **Each reply endpoint has a send gate** (`pm_fs_send_gate.h`;
  [Completion Ports](33-completion-ports.md), "The Process Manager"). A
  request holds a place at `fs_reply_endpoint` or `fs_ctrl_endpoint`, counted
  separately, until its answer arrives there, and at most `IPC_QUEUE_DEPTH`
  places are held per endpoint, so the answers fit the endpoint's queue. A
  place is freed only by an answer whose request id matches a request
  outstanding on that endpoint, late answers included; a hangup or an
  unmatched message frees nothing, and every place is freed when fs-manager
  ends (its endpoint changes or its hangup arrives). A step that finds every
  place held waits in the gate's FIFO and is sent, in order, when the run
  loop's drain frees a place. `FSMGR_IPC_CLONE_CWD_REQ` must reach fs-manager
  before the child it names runs, so it is sent only when `fs_ctrl_endpoint`
  has a free place and is otherwise dropped, never queued; the child then
  starts at the root.
- **The package is not bounded by a transfer buffer.** Each chunk is copied out
  of the PM's transfer buffer into physical pages the job owns, sized from the
  STAT. A package larger than memory allows fails with a log line naming its
  size; a file that is shorter than its STAT said fails rather than spawning a
  truncated image.
- **Buffer ownership is owner-push.** The PM owns the per-job transfer buffer and
  lends fs-manager one R|W grant for the length of one read
  ([Transfer Buffers & DMA](12-dma-transfers.md)).
- **Each step has a deadline** (`PM_FS_REPLY_TIMEOUT_MS`), covering its wait
  for a place and its answer; a filesystem that stops answering fails the
  request instead of parking it forever. The deadline fails the job, not the
  place: a sent step's place stays held until fs-manager answers it, which
  fs-manager does within its own deadline on the process manager's requests.
  A job that fails or is dropped while its step waits for a place leaves the
  FIFO, holding none.
- **Every descriptor is closed.** An fd belongs to the PM's own long-lived
  context, so one left open holds a PM slot in fs-manager for good. A job
  hands its fd to `g_pm.fs_orphans` (`pm_fs_orphans.h`) and moves on without
  waiting. The table sends each CLOSE once, when the send gate has a place
  for it and no step waits: any answer ends the orphan, `WASMOS_ERR_FS_BUSY`
  included, and so does a refused send. It also closes the fd a timed-out
  OPEN returns late. Orphans recorded against an fs-manager endpoint the PM
  no longer uses are dropped, since their descriptors went with it.
- **A request outlives nothing.** If the requester exits while its package is
  read -- including while it is exiting or an unreaped zombie -- the job is
  dropped without spawning or replying.
- **Completion is per request kind** (`pm_spawn_path_complete`,
  `pm_spawn_path_sync_complete`, `pm_spawn_watched_complete`,
  `pm_module_meta_file_complete`, `pm_app_verify_complete`) and answers with the
  request's own codes. A failure is answered with `PROC_IPC_ERROR`, `arg0` = the request
  type and `arg1` = the packed code, exactly as the run loop answers a handler
  that fails before any read.
- **A `#!` script reads twice.** The script is classified, the broker's spawn
  plan names the host executor, and the job reads that in turn. The plan request
  itself still blocks the PM until the broker answers (TODO in
  `pm_path_job_start_broker`).

#### Exit Status and Exit Reason

A process ends with an exit status and a **reason** (`PROC_EXIT_REASON_*`,
`abi/constants.yaml`). The status alone cannot separate a crash from a
deliberate exit, because a guest may exit with any value, including the `-1`
and `-11` the kernel uses for its own terminations. The reason is recorded by
whoever ends the process, at the point it does so:

| Reason         | Recorded by                                                        |
|----------------|--------------------------------------------------------------------|
| `EXITED`       | an exit host call or syscall, or the entry returning               |
| `TRAPPED`      | a guest trap (the entry call fails) or a runtime `abort`           |
| `FAULTED`      | the CPU exception handlers, for a fault in the process's own code  |
| `KILLED`       | `process_kill` (`PROC_IPC_KILL`, PM spawn cleanup), the permission policy, and the frame allocator for a frame violation (status `kernel.FRAME_VIOLATION`, [doc 06](06-memory-management.md#frame-poisoning-and-violations)) |
| `START_FAILED` | the PM, when a package never reaches its entry                     |
| `DEVICE_GONE`  | a driver whose device is gone, ending itself (`proc_exit_reason`, the native `EXIT_REASON` syscall), or its parent killing it for that (`PROC_IPC_KILL` `arg2`) |

An entry that returns rather than calling the exit host call ends the process
with what it returned, reason `EXITED`: its i32 result (0 for
an entry without one). A driver whose `initialize()` fails returns its packed
failure code -- the async service runtime (`wasmos_sys_wasm_async_run`) and the
AssemblyScript `coroutineMain` pass a rejected root task's code through, and
`coroutineMain` reports a coroutine it can never wake as
`WASMOS_ERR_DRIVER_EVENT_LOOP` -- so the failure is the exit status, not a clean
0 (#556). A driver that declines its device returns 0 (doc 16, rule 7).

A process ending itself records `EXITED` or `DEVICE_GONE` and nothing else
(`WASMOS_ERR_PROC_PM_BAD_EXIT_REASON` otherwise, returned to the caller); a
parent's `PROC_IPC_KILL` records `KILLED` (`arg2` 0) or `DEVICE_GONE`. The
others are recorded only by whoever caused them. `DEVICE_GONE` is final,
neither a failure nor a clean stop ([Device Lifecycle](43-device-lifecycle.md));
the supervisor still judges it a failure until #718.

A process stages its status and reason (`process_set_exit`) before it yields
`EXITED`; a kill that lands before that yield replaces them, and a kill of an
already exited process changes nothing. Both are collected together:
`PROC_IPC_WAIT` replies `arg0=pid arg1=status arg2=reason` and reaps the child;
`PROC_IPC_STATUS` reports `arg1=PROC_STATUS_*` and, for a zombie, `arg2=status
arg3=reason`, without reaping.

`PROC_IPC_STATUS` reports `PROC_STATUS_READY` for a live process whose READY
latch is set and `PROC_STATUS_RUNNING` for one that has not announced itself.

#### Watched Spawn

`PROC_IPC_SPAWN_WATCHED` spawns from a path and gives the spawner the child's
lifecycle as events instead of a wait. The request is a
`wasmos_spawn_watch_desc_t` in a transfer buffer the spawner owns
(`arg0=buffer_id arg1=offset arg2=size`); it names the path, the arguments, a
tty pin and a **notify endpoint the spawner must own** — only the spawner may
watch its child. A pin to a vt slot past the fixed four is a pseudo slot,
which only the master that opened it may pin to: the PM checks the requester
against the owner the vt recorded in the kernel (`pty_registry.h`,
`console_pty_owner_set`) and refuses anyone else, or a slot the vt has not
opened, with `WASMOS_ERR_PROC_SPAWN_TTY_NOT_OWNED` -- the same check covers
`PROC_IPC_SPAWN_PATH`'s tty flags. On success the PM writes the child's pid, app flags and its
`.wap` `[deps]` back into the descriptor and replies `arg0=pid arg1=app_flags`,
so the spawner never reads an image. With `SPAWN_WATCH_FLAG_MODULE` the path
is a boot module's app name and the child is built from the module's in-memory
image, with no filesystem read, no arguments and no tty pin; that is how the
supervisor starts the filesystem itself (`WASMOS_ERR_PROC_SPAWN_NO_MODULE` for a
name the image does not carry). The descriptor may also carry a
`wasmos_spawn_caps_v2_t` (register windows, IRQ lines, DMA, the PCI
function), applied while the child
is parked, so a driver holds its hardware access from its first instruction; a
descriptor that does not parse spawns nothing, and one that grants anything
requires the spawner to hold `spawn.grant` (`GRANT_NOT_AUTHORIZED` otherwise;
[Capability and Policy](10-capability-and-policy.md), "Requester Checks").
With `SPAWN_WATCH_FLAG_CAP_LIMIT` the descriptor's `cap_limit` bounds the child:
a package whose manifest names a capability kind outside that mask (`ipc.basic`
aside) is refused `WASMOS_ERR_PROC_SPAWN_CAP_NOT_GRANTABLE`. It is decided on the
package as the process manager read it, so a spawner that showed the user what a
package declares cannot start a different package with more.
`SPAWN_WATCH_FLAG_VERIFIED` says the spawner showed the user the package as
verified: a package that admission does not judge `SYSTEM` or `PUBLISHER` is
refused `WASMOS_ERR_PROC_SPAWN_NOT_VERIFIED`, before the trust policy's own
refusal, and nothing is started. Trust shown from a listing is advisory -- the
app registry may list a package from the build's catalog without reading it
(doc 23, "App Registry") -- and the flag makes the start keep the promise the
listing made; the spawner asks the user again with the package's trust as it
is now (the workbench, doc 20, "Workbench"). It applies to a package read from
a path; with `SPAWN_WATCH_FLAG_MODULE` it is `BAD_DESC`.

A refusal is `PROC_IPC_ERROR` with the code in `arg1` and the **cause chain**
in the descriptor's `error_flags`/`error_chain`, the `{flags, chain}` block of
the error object ([ABI IDL and Error Model](34-abi-idl-and-error-model.md),
"Result representation"). `chain[0]` is `arg1`'s code. A step of the process
manager's own -- no app record (`APP_SLOT_ALLOC`), no room for its copy of the
package (`PACKAGE_STORAGE`), a package that does not parse (`BAD_PACKAGE`) -- is
a `proc_spawn` code by itself; the kernel's process creation failing is
`proc_spawn.SPAWN_FAILED` over the `process`-domain step it failed at
(`TABLE_FULL`, `THREAD_TABLE_FULL`, `ADDRESS_SPACE`, `KERNEL_STACK`, ...). A
descriptor of another version, or in a region not lent to the process manager
READ|WRITE, keeps the block the spawner wrote, so a spawner zeroes
it and reads an empty chain as "`arg1` is all there is".

The watch exists from the child's first instant: both events are reserved
(`ipc_owed_reserve`) before the child is created and attached to it while it is
still parked, and the reply is sent before the child is unparked, so on any one
endpoint the reply precedes every event of the child. No reservation, no child.

- `PROC_IPC_CHILD_READY` (`arg0=pid arg1=liveness endpoint`, or
  `IPC_ENDPOINT_NONE`) is posted by the first READY latch
  (`process_notify_ready`), at most once, and not for a child already exiting.
  A receiver ignores one for a pid it has already seen exit.
- `PROC_IPC_CHILD_EXITED` (`arg0=pid arg1=status arg2=reason`) is posted from
  the reap path beside the context's hangups. The child is auto-reaped, so the
  reap follows its exit at once; `PROC_IPC_WAIT` does not apply to it.

Both come from the PM's `proc` endpoint, only the kernel can send them
(`ipc_send_from` refuses either type from a guest), and both are delivered with
the [hangup](#peer-hangup) guarantee: an owed message is never refused by a full queue
and arrives behind everything queued before it. One reserved for an endpoint
that is gone, or whose id now belongs to another context, is dropped.

#### Package Assets

`PROC_IPC_APP_ASSET` hands on an asset of a running process's package
verbatim -- its `app.manifest`, or the icon the manifest names -- so a task
list or a process listing can show the process by its app's name and icon
without guessing which package it came from (doc 13, "App Manifest").

- **The package is the slot's.** A process the PM started keeps its package in
  its slot (`pm_app_state_t.blob`) until it is reaped: a boot module, or pages
  the PM owns. The request parses it again and finds the asset by name
  (`wasmos_app_asset_find`). The reap may release the slot from another CPU,
  so the slot is looked up under the apps lock (`g_pm_apps_lock`) and an
  owned blob's frames are pinned there (`pfa_pin_pages`; the reference
  outlives the slot's free); the parse and the copy run outside the lock. A
  process without a slot (one the PM did not start from a package), a pid of
  no process, and pid 0 (a slot being released) are `ASSET_NO_PACKAGE`.
- **Never decoded.** The PM copies bytes; the client validates them (a
  manifest with `wasmos_cbor_validate`). The PM runs in ring 0 and the
  package may be unsigned.
- **The client owns the buffer.** The request is a `wasmos_app_asset_desc_t`
  (`wasmos_driver_abi.h`) with the asset's name and a data area in the same
  region, which the caller lends READ|WRITE. The PM writes only into a buffer
  the requesting process itself lent it so (`xfer_buffer_check_lent`; doc 12,
  "Buffer ownership"), never one another process lent the requester, and pins
  its frames for the copy (`xfer_buffer_cpu_pin`), as `PROC_IPC_MODULE_META_FILE`
  does for its descriptor. An asset larger than the data
  area is `ASSET_TOO_LARGE` with the descriptor's `size` set, so the client
  asks again with room. libsys `wasmos/app_asset.h` builds and reads the
  request; the caller sends it as an intent.
- **Anyone may ask.** Assets are what a package shows about itself; any
  process may ask about any process.

The workbench names its Windows menu's groups this way (doc 20, "Workbench").

#### Package Trust Query

`PROC_IPC_APP_VERIFY` answers how far the kernel trusts the package at a path
(`APP_TRUST_*`, `abi/constants.yaml`), so a package can be shown as verified,
unverified or altered before anyone starts it (doc 10, "Signed Packages").

- **The check is a start's.** The package is read by a path job (Deferred Path
  Reads) and judged by `wasmos_app_trust`, the call every start's admission
  makes, so the answer is what a spawn of the same bytes would decide.
  Nothing is started, and the refusal a start logs for an altered package is
  not logged.
- **It holds for the bytes read.** The kernel verifies again on every start;
  the answer is fit for showing a package, never for admitting one.
- **The reply** fills the descriptor's trust level, the package's size and
  the key id its signature record names (zero for an unsigned package; for
  `INVALID` and `ALLOWED` a key that did not verify it), and `arg0` is the
  trust level. The request is a `wasmos_app_verify_desc_t` with the path in
  the same region, which the caller owns and lends READ|WRITE, held to the
  same rules as `PROC_IPC_MODULE_META_FILE`'s; libsys `wasmos/app_verify.h`
  builds and reads it. A path the PM cannot read is `VERIFY_READ`, a file
  that does not parse as a package `VERIFY_NOT_PACKAGE`. The path is read
  with the PM's working directory, the root, so it must be absolute.
- **Anyone may ask.** Any process could learn the same by spawning the path.

#### Signed File Read

`PROC_IPC_SIGNED_FILE_READ` hands over the payload of a signed file at a path
(doc 13, "Signed Files") once the kernel has checked it, so a service can rely
on a file the build produced -- the app registry's app catalog -- without
verifying signatures itself.

- **Verified with the package keys.** The file is read by a path job
  (Deferred Path Reads) and judged by `wasmos_signed_file_verify`
  (`wasmos_app.c`), which checks the container (magic, version, header size,
  the kind the request names, a payload of at most
  `WASMOS_SIGNED_FILE_MAX_PAYLOAD`, sizes that add up to the file) and the
  signature record exactly as a package's: the compiled-in system key gives
  `SYSTEM`, a key the keyring registered `PUBLISHER`, anything else `INVALID`;
  an unsigned file is `UNSIGNED`. The allowlist does not apply: it names
  packages.
- **What the caller reads is what was verified.** The PM copies the payload
  out of the bytes it judged into the request's data area, and writes the
  trust level, the payload's size and the signing key id into the
  descriptor. A container that does not parse is `SIGNED_FILE_BAD_FORMAT` and
  hands over nothing; a payload larger than the data area is
  `SIGNED_FILE_TOO_LARGE` with the descriptor's `payload_size` set, so the
  client asks again with room. Trust is the caller's to judge: the reply
  carries it in `arg0`, the payload size in `arg1`.
- **The client owns the buffer.** The request is a `wasmos_signed_file_desc_t`
  (`wasmos_driver_abi.h`) with the path and a data area in the same region,
  which the caller lends READ|WRITE, held to the same rules as
  `PROC_IPC_APP_ASSET`'s data area. libsys `wasmos/signed_file.h` builds and
  reads it; the caller sends it as an intent. A path the PM cannot read is
  `SIGNED_FILE_READ`, a descriptor that does not parse `SIGNED_FILE_BAD_DESC`.
  The path is read with the PM's working directory, the root, so it must be
  absolute.
- **Anyone may ask.** A signed file is no secret; any process could read it.

#### Service Registry

The PM maintains a flat list of named services.  A name holds at most
`WASMOS_SVC_NAME_MAX = 36` bytes including its NUL.  `SVC_IPC_REGISTER_DESC_REQ`
registers from a `svc_register_desc_t` in a transfer buffer; `SVC_IPC_REGISTER_REQ`
and `SVC_IPC_LOOKUP_REQ` (`0x220`/`0x221`) carry the name packed in the four
argument words, so they reach names of up to 16 characters only.

`SVC_IPC_REGISTER_REQ` registers the endpoint it is sent from, which is also
where the reply goes. A service that sends it from a reply or control endpoint
registers that endpoint, and its clients' requests land where the service's
loop does not serve them. The descriptor form names the served endpoint
(`service_endpoint`) apart from the reply endpoint, which must belong to the
same context.

A request that names a transfer buffer -- a descriptor, a class name, or the
area a class lookup fills -- names one the caller owns, or holds a borrow on
with the right the access needs. The PM copies out of it and into it with the
caller's own authority, within the buffer's own size, holding its frames for
each copy ([Transfer Buffers & DMA](12-dma-transfers.md), "Copies"): a range
that leaves the buffer is refused with `WASMOS_ERR_PROC_PM_CALLER_FSBUF`, and
a release on another CPU frees the frames only after the copy.

##### Name Watches: await a dependency, never poll for it

A service that needs another resolves it by **watching its name**, not by
retrying a lookup. `SVC_IPC_SUBSCRIBE_NAME_REQ` takes a
`svc_name_subscribe_desc_t` (notify endpoint, cookie, name) in the caller's own
transfer buffer; from then on the PM pushes `SVC_IPC_NAME_EVENT` (`arg1=cookie
arg2=endpoint arg3=pid`) to the notify endpoint whenever the name is *bound*:
first registered, re-pointed by its owner, or claimed by a new owner after the
previous one died. Subscribing does not replay an existing binding, so a watcher
subscribes FIRST and looks the name up SECOND; the reverse order loses a
registration that lands between the two. There is no unbind event: names are
not removed, and a provider's death reaches the clients talking to it as
`WASMOS_IPC_HANGUP`. The PM keeps no waiter table and no timers -- a dead
subscriber's record is reclaimed when a bind would address it. A bind is never
lost to a full queue: a subscriber that cannot take the event keeps its latest
undelivered bind, and the PM offers it again on each dispatch until it is
delivered or replaced by a newer one, so the watcher learns the current
binding, never a stale one.

libsys builds the client half on this (`wasmos_sys_svc_watch_*`,
`wasmos_sys_svc_await_start`; native and Zig mirrors,
[libsys](14-libsys-and-service-runtime.md)): a persistent watch per peer,
deduplicated by endpoint, which a client keeps across a provider's restart and
re-arms with `wasmos_sys_svc_watch_forget` on hangup, and a one-shot await with
a timeout on top, failing with `WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT`. Because a
dependency is awaited, a service registers and sends READY as soon as its own
endpoint is live, and the order in which services start is not a correctness
property: a request that needs a missing peer gets a deferred reply.

##### Class-Based Discovery

Source: `src/kernel/service_class_registry.c`

Direct lookup by a concrete provider name (e.g. `virtio.net`) couples clients to
a specific driver and cannot express *"any interface of this kind"* or *"which
of several"*.  A provider therefore registers under an optional **virtual
class** plus an **instance** index, alongside its concrete name, in one
`SVC_IPC_REGISTER_DESC_REQ`:

| Operation (`wasmos/ipc.h`)     | Opcode                         | Effect                                                    |
|--------------------------------|--------------------------------|-----------------------------------------------------------|
| `wasmos_svc_register_class`    | `SVC_IPC_REGISTER_DESC_REQ`    | Bind name and `(class, instance)` to an endpoint          |
| `wasmos_svc_lookup_class`      | `SVC_IPC_LOOKUP_CLASS_REQ`     | Enumerate `{instance, endpoint, pid}` in instance order   |
| `wasmos_svc_subscribe_class`   | `SVC_IPC_SUBSCRIBE_CLASS_REQ`  | Receive `SVC_IPC_CLASS_EVENT` for a class                 |
| —                              | `SVC_IPC_UNREGISTER_CLASS_REQ` | Retire a registration; its owner only                     |
| —                              | `SVC_IPC_UNSUBSCRIBE_CLASS_REQ` | Drop a subscription                                      |

A class name holds at most `WASMOS_SVC_CLASS_MAX = 16` bytes including its NUL.
`SVC_IPC_LOOKUP_CLASS_REQ` names the caller's buffer (`arg0`, the class name
at offset 0) and the most entries to write (`arg1`). The PM overwrites the
buffer with `svc_class_entry_t` records, at most `arg1` and at most as many as
the buffer holds, and replies with the total number of providers in `arg0`; a
total above what was written means more exist.
A `(class, instance)` held by another owner is refused with
`WASMOS_ERR_PROC_PM_SVC_CLASS_TAKEN`; a second registration by the same owner
updates the endpoint without an event.

Multiple providers may share one class — `virtio-net` registers `class="net.ifc"`
with its instance index; another NIC driver takes another instance, with no
client change.  Consumers resolve the class, not the driver.

The concrete name is bound by the same request, before the class, and is owned
as well: a name held by another live context is refused
`WASMOS_ERR_PROC_PM_SVC_NAME_TAKEN` and no class entry is made. Each of several
provider processes of one class therefore derives BOTH a distinct instance and
a distinct concrete name from something unique to what it serves: a
filesystem backend takes both from its mount path
(`wasmos_class_instance_fingerprint`, `wasmos_svc_name_from_mount`;
`wasmos_driver_abi.h`), since a
unit number repeats when two partitions share a disk. A fixed name or instance
lets the first process register and refuses every other, which a test with a
single instance does not show.

This lives in the PM/kernel — a `(class, instance) → endpoint + metadata` table
beside the name table — for three reasons that rule out a standalone
lookup *service*:

- **Bootstrap.** A separate registry would itself need a well-known endpoint to
  be found; the kernel-resident PM endpoint is already that root.
- **Death reaping.** Registry entries must vanish when a provider dies, or
  lookups hand out dead endpoints.  The PM already owns process lifecycle and
  the exit hook, so it purges entries (and fires remove-notifications) for free.
- **Anti-spoof.** "Who may register under class `net.ifc`?" must be
  capability-gated, or any app could impersonate an interface; claiming a class
  requires `svc.class` (`CAP_SVC_CLASS_REGISTER`).

The registry emits only **existence** events to class subscribers:
`SVC_CLASS_EVENT_ADD` for a new provider, `SVC_CLASS_EVENT_REMOVE` for one
retired or dead.  **Domain** events — link up/down,
media change — are provider-specific and travel over the provider's own protocol
(e.g. a `NETDRV_IPC_LINK_NOTIFY` from the NIC driver), not the registry.

Guardrail: the kernel piece stays limited to register / lookup / enumerate /
existence-notify / death-reap.  All *policy* — human-facing naming (`eth0`),
address assignment, routing, provider selection — lives in the consuming service
(for networking, the net-stack; see
[Networking](22-networking-virtio-net-and-stack.md)).  This keeps the registry a
small primitive rather than a framework in the kernel.

#### Startup (spawn-info)

The four entry args are always zero. The child retrieves all startup values from its
**spawn-info buffer** — a child-owned xfer buffer holding a versioned
`wasmos_spawn_info_t` header (`proc_endpoint`, `tty`, `module_count`,
`module_index`, argument list). WASM apps read it via the `spawn_info_buffer`
hostcall (`wasmos_startup_proc_endpoint()` / `_tty()` / `_module_count()` /
`_module_index()` / `_args()` / `_argv()` accessors); native drivers/services via `api->spawn_info(&hdr, buf, cap)`.
Service endpoints are resolved dynamically via `svc_lookup()` rather than bound
statically at spawn. See [Runtime and Packaging](13-runtime-and-packaging.md).

#### Arguments

A process's arguments travel as a **list**: each argument followed by a NUL,
`args_len` counting every byte. The list is the same from the spawn request
(`PROC_IPC_SPAWN_PATH`, `_SYNC`, `SPAWN_WATCHED`, a broker plan's `host_args`)
through the process manager to the child's spawn-info buffer, and nothing on
the way splits or joins text, so an argument may hold spaces. Every language's
startup code (C `wasmos_startup_argv`, Zig `cliArgs`, Rust, Go, AssemblyScript)
splits at the NULs only; a last argument without its NUL was cut and is dropped.

Text a person writes -- a shell line, a script's `exec`, `sysinit.rc`, a
supervisor spec's `-- args` -- becomes a list ONCE, at that edge, through
`wasmos_args_from_text` (`wasmos/args.h`): spaces and tabs separate, `"..."` and
`'...'` quote, `\` escapes. A service that builds a spec from values it holds
quotes them with `wasmos_args_quote_append`. `wasmos_startup_args` gives the
list joined by spaces for `key=value` scanners and cannot represent an argument
with a space.

---

### Buffer-Borrow Mechanism

Bulk data between processes uses the buffer-borrow model. The architectural
object is a **transfer buffer** owned by one context and lent to another
context with explicit read and/or write grants. The same model is reused for
file data, spawn payloads, broker plans, packet payloads, and other non-message
bulk transfers.

**Buffer kinds:**

| Kind                    | Value | Used for                 |
|-------------------------|-------|--------------------------|
| transfer/xfer buffer    | 1     | Generic transfer buffer  |
| framebuffer buffer      | 2     | Framebuffer pixel data   |

**Semantics:**

1. A context owns a transfer buffer object for a given kind.
2. A borrower is granted access to that same buffer object with explicit
   read/write flags.
3. The borrower reads or writes through the granted borrow.
4. Releasing the borrow drops access to that shared buffer object; it does not
   imply "switch to a second reply buffer" or "upgrade the same borrow."

**Code-facing contract matrix:**

| Area               | Intended rule                                                                                                                               |
|--------------------|---------------------------------------------------------------------------------------------------------------------------------------------|
| Ownership          | A context may own multiple distinct buffer objects (each a stable `buffer_id`), including several of the same kind — one per live operation |
| Owner access       | The owner always retains implicit read/write access to its own object                                                                       |
| Borrow grant       | A borrow creates one grant from one owner object to one borrower context with explicit flags                                                |
| Object identity    | Borrower access is to the same underlying owner object, not a copied or shadow reply buffer                                                 |
| Concurrent grants  | One owner may lend to multiple borrowers, and one borrower may hold multiple grants to distinct owners at once                              |
| Release            | Release is grant-specific; releasing one grant must not affect other live grants                                                            |
| Revocation         | Dropping one owner revokes only grants sourced from that owner                                                                              |
| Transfer policy    | Transfer borrows require a nonzero external owner distinct from the borrower                                                                |
| Framebuffer policy | Framebuffer borrows are local-only and do not name an external owner                                                                        |
| DMA attach point   | DMA mapping attaches to one grant, not to the borrower context as a whole                                                                   |
| DMA directions     | `TO_DEVICE` requires read access; `FROM_DEVICE` requires write access; bidirectional DMA requires both                                      |
| DMA teardown       | Release while mapped is invalid; unmap clears DMA state but preserves the grant                                                             |

**Borrow constraint:**

A borrower holds at most one active borrow **per object**
(`WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED` otherwise), but the object may be lent
to several borrowers at once, and a borrower may hold multiple simultaneous
borrows to *distinct* objects. A relay reading from one buffer and writing to
another simply holds two independent borrows (`borrow_id`s). `buffer_id` and
`borrow_id` are stateless integer handles passed on the IPC wire.

**Borrow offers:** `BUFFER_BORROW_OFFER (0x4)` is not a right. An owner
borrowing with it asks the kernel to tell the grantee endpoint about the
borrow: the kernel reserves an owed `WASMOS_IPC_BORROW_OFFER` notice
([Peer Hangup](#peer-hangup)) carrying the buffer and the borrow, and delivers
it once the borrow exists, so the notice is never refused by a full queue.
The borrow glue strips the flag before the core takes the borrow, so the
grant's rights stay READ and WRITE; a reborrow naming it is refused
`WASMOS_ERR_XFER_BUFFER_INVALID_FLAGS`. A lender has at most
`IPC_OFFERS_OWED_MAX` (32) offers per destination endpoint that have not yet
entered its ring (the count is given back as the notice is queued, not when
the grantee answers), keyed by (lender, endpoint) so one client cannot block another's.
It is how a completion channel opens
([Completion Channels](33-completion-ports.md), "Opening a channel").

The rule binds a context, not a request, and it binds whoever the lender is: a
context that already holds a borrow of an object refuses a second one from any
lender. A relay that forwards one request at a time to a downstream context
reborrows per request and unborrows at the answer
([Transfer Buffers & DMA](12-dma-transfers.md), "FS read/write relay"). A
relay that may have several requests naming the same object in flight to the
same downstream context holds ONE reborrow for all of them, counted and keyed
by its upstream borrow: the first request takes it, each downstream answer
drops a reference, and the last reference is unborrowed when the last answer
arrives, BEFORE the relay answers its own client, so a client gets its buffer
back with no grant of the relay's beneath it. The one exception is an unborrow
refused with `DMA_MAPPED` (a disk transfer still mapped below the relay's
grant): the relay records the reborrow for reuse and retries the unborrow
until it succeeds or the upstream borrow is gone, and until then the client
holds its buffer with that grant beneath it; the client's own release ends it
by the teardown cascade. A second exception is fs-manager's deadline on a
request of the process manager's, which answers `WASMOS_TIMEOUT` while the
backend may still write the buffer: the process manager then releases that
buffer and never reuses it, and the release revokes every grant below it.
fs-manager does so toward
each backend for every client buffer it forwards, through its channel
library, which keys the reborrow by fs-manager's upstream borrow
([Completion Channels](33-completion-ports.md), "Zero copy: the client's
target, reborrowed"; implemented for plain-IPC clients, designed for channel
clients).
Below a relay, two upstream contexts reborrowing one object to a shared
downstream context (two filesystem backends to one partition manager) still
meet `ALREADY_BORROWED`, at the second upstream's own reborrow: the
downstream context holds one borrow of the object.

#### Broker Contract Clarification

Brokered executable-plan delegation is the canonical example of the intended
borrow contract:

1. The caller owns a transfer buffer containing the request payload.
2. The broker is granted read access to that request buffer.
3. The plan reply is written through a separate write-capable transfer-buffer
   borrow.
4. Releasing one borrow only removes access to that one borrowed buffer
   object; it does not "flip" the process onto some implicit alternate buffer.

If an implementation only tracks one active borrow per borrower context, that
implementation is narrower than the broker contract and must be treated as a
known limitation to remove, not as the architectural rule.

**DMA Buffer Borrow** — three-phase lifecycle:

| Host call          | Operation                                  |
|--------------------|--------------------------------------------|
| `dma_map_borrow`   | Map borrow for DMA; returns device address |
| `dma_sync_borrow`  | Sync CPU/device coherency                  |
| `dma_unmap_borrow` | Unmap and release DMA mapping              |

---

### `libsys` Event Loop

`libsys` provides select-based event loops for WASM and native services.

#### `wasmos_sys_event_loop_t`

```c
typedef struct {
    int32_t receiver_endpoint;
    int32_t select_id;           /* select set for blocking wait */
    int32_t next_request_id;
    void (*default_on_message)(void *user, const wasmos_ipc_message_t *msg);
    void *default_user;
    wasmos_sys_intent_t  intents[WASMOS_SYS_INTENT_MAX];   // 16 slots
    wasmos_sys_handler_t handlers[WASMOS_SYS_HANDLER_MAX];  // 16 slots
    int32_t poll_timeout_ms;     /* 0 = park until a message arrives */
    void (*on_timeout)(void *user);
    void *timeout_user;
    int32_t intent_destination[WASMOS_SYS_INTENT_MAX]; /* parallel to intents */
    int32_t extra_endpoints[WASMOS_SYS_LOOP_EXTRA_ENDPOINTS]; // 7 slots
    int32_t extra_count;
    int32_t take_cursor;         /* round-robin start of the next take */
} wasmos_sys_event_loop_t;
```

`wasmos_sys_event_loop_init` creates a select set via `wasmos_ipc_select_create`
and calls `wasmos_ipc_select_add(select_id, receiver_endpoint)`.

**Intent** (`wasmos_sys_intent_t`): a pending outgoing request tracked by
`request_id` and by the endpoint it was sent to. When a reply arrives with a
matching `request_id` FROM that endpoint, the intent's `on_resolve` callback
fires. Request ids are unique per sender only, so a message from another peer
with the same id goes to the handlers (#554). The rule assumes a peer does not
send its own request to the requester's loop endpoint with an id that collides
with an answer it owes; no service in the tree does.

**Handler** (`wasmos_sys_handler_t`): a registered callback for a specific
incoming `msg_type`.

#### Dispatch

`wasmos_sys_event_loop_poll(loop, budget)` processes up to `budget` messages:

1. The first message comes from `ipc_select_wait_recv(select_id, endpoint, …)`:
   one host call that parks on the loop's select set (no busy-polling), returns
   at once when a watched endpoint already has a message, and then receives
   from `endpoint` alone, the loop endpoint whose turn it is. A wake for another
   endpoint of the set takes from the loop's endpoints in turn; an endpoint the
   caller added to the set itself is never received from, so its message stays
   queued for the caller and the poll returns 0.
2. The rest of the budget takes only messages already queued
   (`ipc_try_recv_messages`), from the loop's endpoints in turn. A loop without
   a select set takes only this path and never parks.
3. A `WASMOS_IPC_HEALTH_REQ` probe is answered by the loop itself.
4. Check intents by `request_id` and source first (reply correlation).
5. If no intent matches, check handlers by `msg_type`.
6. If no handler matches, call the default handler.

This gives replies priority over unsolicited traffic.

#### Usage Pattern

Services use exactly one event loop per endpoint:

```c
wasmos_sys_event_loop_t loop;
wasmos_sys_event_loop_init(&loop, my_endpoint, 1);
wasmos_sys_event_register(&loop, FS_IPC_READ_REQ, handle_read, NULL);
wasmos_sys_event_set_default(&loop, handle_unknown, NULL);

for (;;) {
    wasmos_sys_event_loop_poll(&loop, 16);
}
```

Multiple ad-hoc receive loops on the same endpoint are an anti-pattern; they
cause response stealing.

---

### Synchronous request/response IPC — deadlock hazard (futures bridge implemented; migration pending)

The prevailing service pattern issues a request and then **blocks** on a reply
(`wasmos_ipc_send` + `wasmos_ipc_recv_message`, or `wasmos_ipc_call`). When two
services each block on the other, they deadlock. This is a structural hazard,
not an incidental bug:

- Concrete instance: `fs-manager`, while handling a class-discovery event for a
  newly discovered FS backend, synchronously queried `device-manager`
  (`DEVMGR_QUERY_MOUNT_REQ`) for boot metadata — while `device-manager` was
  itself blocked waiting for `fs-manager` to answer its `/boot` rules read.
  Mutual wait → boot hang.
- Even without a hard deadlock, blocking round-trips serialize otherwise
  independent work and make boot ordering timing-sensitive (a caller that
  blocks cannot service unrelated requests that arrive meanwhile).

**Direction: futures/promises IPC-future bridge (implemented; adoption in
progress).** A request returns a future/promise; the caller keeps pumping its
single generic `wasmos_sys_event_loop` (one receiver per endpoint), and the
reply is delivered as an event that resolves the future and runs its
continuation. No service ever parks inside a nested receive, so cross-service
call cycles cannot deadlock and a service always keeps serving.

The IPC-future bridge itself is now implemented — `src/libsys/native/ipc_future_native.c`
and `src/libsys/wasm/ipc_future_wasm.c` — and is already adopted by the
net-stack (its `virtio.net` service lookup and initial `NETDRV_IPC_LINK_GET`
run as native coroutines awaiting future resolution; see
[Coroutines, Futures, Promises](32-coroutines-futures-promises.md) §50/§51).
The pending work is not the bridge but the migration: removing synchronous
request/reply from the remaining call sites. Until that migration completes,
avoid synchronous service→service calls inside a handler for another service's
request.

At those remaining sites, `wasmos_ipc_call` (`src/libc/include/wasmos/ipc.h`)
blocks on its source endpoint and consumes and discards every message there
but the reply, which it matches by `request_id` and sender. Its source
endpoint is therefore a private reply endpoint, never a service endpoint: on
one, the call drops the requests that arrive while it waits.

---

### Invariants

1. **One endpoint, one receiver.** A single receive pump owns each service
   endpoint.  The select-set mechanism (`sched_event_t.wait_list`) supports
   multiple concurrent waiters per endpoint, but the service model uses one.

2. **Bulk data through borrows, not messages.** File content, spawn payloads,
   executable plans, pixel buffers, and packet data flow through borrowed
   kernel-managed transfer buffers. IPC messages carry only metadata.

3. **Source endpoint ownership verified at send.** Non-kernel senders must own
   `message->source`.

4. **Reply authenticity checked at `IPC_CALL`.** The syscall layer verifies
   the reply source endpoint is owned by the expected context. Endpoint
   ownership authenticates who holds a SOURCE endpoint, not who has authority
   over a service: a peer that must act only for the service's authority (a
   filesystem backend accepting an unmount only from the context `fs_manager`
   answered BACKEND_INFO as) records that context itself
   ([Filesystem Stack](18-filesystem-stack.md), "Backend Trust") and compares
   the message's source owner with it.

5. **Capability grants are declared at spawn.** No hardware capability can be
   acquired through IPC after process spawn.

6. **Endpoints and select sets are released on process reap.**
   `ipc_endpoints_release_owner` is called during process reap. It tears down
   the context's select sets first, as `ipc_select_destroy` would (watchers
   removed, waiters aborted, id and quota freed), then its endpoints.

7. **No busy-polling in services.** Services must use `wasmos_ipc_recv_message`
   (blocking single-endpoint) or `wasmos_ipc_select_wait` /
   `wasmos_ipc_select_wait_recv` (blocking multi-endpoint) rather than polling
   `wasmos_ipc_try_recv_message` in a spin loop.  The scheduler does
   not yield on spin loops; only blocking waits release the CPU.

8. **Poll-hub registration is exclusive.** Once `ep->poll_struct` is created
   and a watcher is registered, the watcher persists until `ipc_select_destroy`,
   or the reap of the set's owner, removes it.  Endpoints and select sets must be destroyed in a consistent
   order to avoid dangling watcher pointers.
