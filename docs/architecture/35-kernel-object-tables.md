# Kernel Object Tables

> **Documentation status: Implemented reference.** Everything described here
> ships: `idtable` (`src/shared/idtable.{h,c}`), `ktable`
> (`src/kernel/ktable.c`), and every row of the adopters table.

A recurring shape in the kernel: a table of objects that user space refers to by
an opaque id. Endpoints, select sets, and native-driver borrows are all this. The shape is small enough to look like it does not
need a component, which is why it was written out longhand twice before this
document existed — and each hand-written copy got a different subset of it right.

## The five obligations

A table of id-addressed kernel objects owes its callers all of these. Missing any
one has already produced a bug in this tree.

1. **Grow on demand.** A fixed array is a ceiling chosen before the workload was
   known. The select table was 32 slots — 2.8 KB — against a boot that brings up
   roughly twenty processes, each wanting one.
2. **Never hand out a live id.** The id counter is monotonic and wraps. On wrap
   it must skip ids that a live object still holds, or the new object shares an
   id with the old and traffic for one lands on the other. This was a real
   endpoint-table bug.
3. **Never hand out a reserved id.** `0` and the "no object" sentinel must not be
   allocatable, so a caller can use them unambiguously.
4. **Bound each owner.** Without a per-context ceiling, one context takes the
   whole table and every other context is starved: a service that cannot create
   a select set cannot park, and one that cannot create an endpoint cannot be
   reached. The refusal alone is not the property — a global limit gives that.
   The property is that the *neighbour still works*.
5. **Release by owner.** A dying context takes its objects with it, and only its
   own. Anything else leaks the table across process churn.

## The component

`idtable_t` (`src/shared/idtable.h`) implements all five over the
`list_t` array-chunk backend (`src/shared/list.h`). The element type embeds
`idtable_header_t` as its first member:

```c
typedef struct {
    idtable_header_t header;   /* id, owner_context_id, in_use */
    ...                        /* whatever the object is */
} my_object_t;
```

The header and the table (`src/shared/idtable.h`):

```c
typedef struct {
    uint32_t id;               /* 0 while the slot is free */
    uint32_t owner_context_id;
    uint8_t in_use;
} idtable_header_t;

typedef struct {
    list_t store;              /* LIST_IMPL_ARRAY_CHUNK */
    uint32_t next_id;
    uint8_t id_wrapped;
    uint32_t per_owner_max;    /* 0 = unbounded */
    uint32_t elem_size;
} idtable_t;
```

`idtable_init(table, elem_size, chunk_capacity, per_owner_max)` and
`idtable_destroy` set a table up and tear it down. `idtable_alloc` / `idtable_get` / `idtable_free` / `idtable_count_for_owner` /
`idtable_release_owner`, and the walk `idtable_first` / `idtable_next`, are the
rest of the surface. A walk is in the store's order, not allocation order, and it
survives `idtable_free` of any element, the one it just returned included: the
store is always the array-chunk list, whose removal clears a slot without
moving or freeing memory, so the walk returns every other live element exactly
once and never a freed one (`list.h`, ITERATOR INVALIDATION). A `per_owner_max` of zero means
unbounded, so a table with no starvation concern does not have to invent a
number. Failures are the generated transport axis (`WASMOS_FULL`, `WASMOS_NOENT`,
`WASMOS_INVAL`, `WASMOS_NOMEM`), never a bare `-1`: `idtable_alloc` returns
`WASMOS_FULL` both at the owner's quota and when the store cannot grow. The
reserved ids are 0 and `IDTABLE_ID_NONE` (`0xFFFFFFFF`).

## One component, kernel and guest

`list` and `idtable` live in `src/shared` and name no allocator of their own:
they call `container_alloc` / `container_free` (`src/shared/container_alloc.h`),
which each image that links them defines once. The kernel defines them over
`kmem` (`src/kernel/kmem.c`), so its tables are kernel-global; a guest links
`src/shared/container_alloc_libc.c`, so its tables live in its own heap. The
sources include only `<stddef.h>`/`<stdint.h>`, `"string.h"` and
`"wasmos_status.h"`, which the kernel resolves to its own headers and a guest
to its libc and the generated ABI header; a guest reaches `src/shared` by quote
include only (`-iquote`), so nothing there can shadow its libc.

## What it deliberately does not do

**It holds no lock.** Every function assumes the caller's table lock is held.
This is not an oversight to fix later: the endpoint table's lock order is
table-lock then per-object lock, taken that way so a lookup cannot be raced by a
release, and a lock inside the component would either duplicate that or invert
it. Ownership of the lock stays where the ordering is decided. See
`docs/LOCK_HIERARCHY.md`.

**It does not cache a per-owner count.** `idtable_count_for_owner` walks. That is
O(n) per allocation, which is fine because allocation is rare and a cached count
is one more invariant to maintain across every release path — including the ones
that only run during teardown.

**It does not index by id.** Lookup walks too. An array indexed by id is O(1) but
reintroduces the fixed ceiling, which is obligation 1. Where a caller needs O(1)
on a hot path, it should hold the object pointer rather than re-resolving the id:
`ipc_select_signal` already takes the object, not the id.

## Tables read without a lock

`idtable` serves tables that are looked up under their own lock. The process and
thread tables are not: `process_find_by_pid` runs without a lock in the dispatch
path, and `cpu_local` caches a `process_t*` and a `thread_t*` across
operations. Such a table needs two things `idtable` does not promise -- a reader
that races growth safely, and element addresses that never change -- and owns
its free-slot rule itself (a process state machine, a dispatch claim), so it
needs no id allocator.

`ktable_t` (`src/kernel/include/ktable.h`) is that table:

- **Chunks never move and are never freed.** Elements live in chunks of a fixed
  count, each one `kmem_alloc`. The element size is rounded up to
  `KTABLE_ELEM_ALIGN` (64 bytes) and the chunk is aligned to it. An element's address and its index are stable
  for the life of the kernel.
- **Growth publishes, readers acquire.** A directory of chunk pointers maps an
  index to its chunk. `ktable_grow` initialises every element of a new chunk
  (`init_elem`, when the table has one) before it publishes the chunk with a release store, so a reader
  never sees an uninitialised element. A full directory is replaced by a larger
  copy; the old one is kept, because a reader may still be walking it, and the
  directories kept sum to less than the live one.
- **Readers take no lock.** `ktable_at` and `ktable_capacity` may run anywhere,
  also during a grow. A walk runs from index 0 to the first NULL; one that races
  a grow may miss the newest chunk, and never returns a bad element.
- **Growth is the caller's to serialise.** `ktable_grow` holds no lock: the
  process and thread tables grow under their own table locks, the same ones
  that serialise claiming a slot.

A table with stable pointers but a locked reader -- the per-process side tables
of the runtimes, IPC_CALL reply slots -- needs neither of the first two
properties and uses a chunked `list_t` (`LIST_IMPL_ARRAY_CHUNK`) under its lock.

## Adopters

| Table                     | State                                                                                                                               |
|---------------------------|-------------------------------------------------------------------------------------------------------------------------------------|
| IPC endpoints (`ipc.c`)   | Adopted. The hard case: a per-object lock, a lock ORDER that matters, and teardown work of its own — all of which stayed in `ipc.c` where they belong. Chunks of 16, 64 per context (`IPC_ENDPOINT_PER_CONTEXT_MAX`). |
| IPC select sets (`ipc.c`) | Adopted, and no longer a fixed array. Ids stopped being array indices, which removed a latent bug: a destroyed slot could be reissued to another context while a waiter still held it. Chunks of 32, 8 per context (`IPC_SELECT_PER_CONTEXT_MAX`). |
| Supervisor units (`src/services/supervisor`) | Adopted, in a guest. It replaced a 32-slot array that a boot already filled to 23. No owner and no per-owner quota (both 0): a unit outlives its submitter. A retracted unit is released at once, inside walks too (a cascade, a retracted tree), which the walk guarantee above allows. Listings sort the held units by id once, so `svc list` stays O(n log n). |
| Native-driver borrows (`native_driver.c`, `g_nd_borrows`) | Adopted. Chunks of 16, 64 per owner. |
| vt slots (`src/services/vt/vt_slots.c`) | Adopted, in a guest. Chunks of 4, no per-owner quota. A slot's id is its number plus 1. |
| Process and thread tables (`process.c`, `thread.c`) | `ktable_t`, above: no fixed size, lock-free readers. Chunks of 32 processes and 64 threads. |
| Futex table (`futex.c`)   | Entries live for the system's lifetime; obligations 2–5 do not apply as written.                                                    |

When adding a new id-addressed object table, use this rather than writing the
five out again. When touching one of the hand-written ones, moving it here is
worth more than patching the obligation you came for.
