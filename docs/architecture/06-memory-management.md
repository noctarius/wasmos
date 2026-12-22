## Memory Management

> **Documentation status: Mixed reference and proposal.** Existing allocators,
> mappings, and linear-memory behavior are reference material; migration phases
> and open decisions are future work.

This document covers the WASMOS kernel memory subsystem in full implementation
detail: the physical frame allocator, the paging layer, memory contexts,
the user virtual address space layout, shared memory, user-pointer copy,
and the slab allocator. The authoritative sources are `src/kernel/physmem.c`,
`src/kernel/arch/x86_64/paging.c`, `src/kernel/memory.c`, `src/kernel/slab.c`,
`src/kernel/kmem.c`, and their headers.

---

### Physical Frame Allocator

The PFA (`src/kernel/physmem.c`) manages physical pages. It is initialized
from the UEFI memory map immediately after the kernel takes over from the
bootloader.

#### Free-Range List

Available physical memory is tracked as a sorted array of
`pfa_range_t { base, pages }` extents. Adjacent extents are coalesced on
insert and free, and an extent emptied by an allocation is removed. Physical
address 0 is excluded (`add_range` skips page 0 if `base == 0`).

The memory map is scanned into a static 128-entry boot table (map extents
beyond it are dropped). `pfa_upgrade_ranges()` then moves the list into a table
allocated inside the bootstrap window and sized for the worst case: free
extents are never adjacent, so an extent of `p` pages that entered the list
splits into at most `ceil(p / 2)` of them, and the capacity is half the usable
pages plus one per boot extent (about 8 bytes per page of RAM). A free or a
`pfa_alloc_pages_above` middle split therefore always has a slot; finding the
table full means a frame came from outside the allocator, and halts via
`PFA_BUG`. Halts if the table cannot be allocated.

Invariant: every frame freed is on the free list again, so a contiguous run
that a burst of small allocations fragmented is whole again once they are freed.

Usable EFI memory types accepted:
- `EFI_MEMORY_TYPE_CONVENTIONAL (7)`
- `EFI_MEMORY_TYPE_BOOT_SERVICES_CODE (3)`
- `EFI_MEMORY_TYPE_BOOT_SERVICES_DATA (4)`

The kernel image is carved out of the free list via `reserve_range(__kernel_start,
__kernel_end - __kernel_start)` after the EFI map is scanned.

#### Reference Count Array

A byte-per-page refcount array tracks allocation state:

- **Bootstrap:** `g_refcount_static[16384]` in BSS covers the first 64 MB
  (16384 × 4KB = 64 MB, consuming 16 KB of BSS).
- **Upgrade:** `pfa_upgrade_refcount()` allocates a dynamic array sized to
  `max_physical_address / 4096` pages from the just-initialized free list,
  copies the static data, and switches `g_refcount` to the dynamic array.
  Halts on upgrade failure.
- **Placement:** `pfa_init` runs before `paging_init` builds the physmap, when
  the image window aliases only the first `KERNEL_BOOTSTRAP_WINDOW_BYTES`
  (64 MiB on x86_64, 4 GiB on aarch64, built by `entry.S`). The refcount array
  and the free-extent table are both written through that alias, so both are
  allocated below it; a window that cannot hold them halts boot rather than
  faulting. The image window stays mapped under every root, so the pointers
  remain valid after `paging_init`.

Count values: 0 is free, 1-254 are references held, and 255
(`PFA_REF_QUARANTINED`) marks a quarantined frame (§Frame Poisoning and
Violations). A pin past 254 is a violation.

A one-bit-per-frame poison bitmap sits beside the array: in BSS for the first
64 MiB, and after the dynamic array, in the same allocation, once it is
upgraded.

#### Allocation and Free

| Function                             | Behavior                                                                   |
|--------------------------------------|----------------------------------------------------------------------------|
| `pfa_alloc_pages(n)`                 | First-fit from range list; advances `range->base`                          |
| `pfa_alloc_pages_below(n, max_addr)` | First-fit below `max_addr` ceiling                                         |
| `pfa_free_pages(base, n)`            | Decrements refcount; pages reaching 0 are re-inserted sorted and coalesced |
| `pfa_pin_pages(base, n)`             | Increments refcount (used for shared-memory pinning)                       |

Both `pfa_alloc_pages` and `pfa_alloc_pages_below` return 0 on failure.
The caller must check before use; no fallback or retry is performed.

#### Frame Poisoning and Violations

Poisoning is always on; there is no build switch. `mm_init` enables it with
`pfa_poison_enable` once `paging_init` has built the physmap, through which
the allocator reaches every frame. Frames freed before that hold no pattern
and are not checked.

- **Poison on free.** When a frame's last reference drops, `pfa_free_pages`
  fills it with `PFA_POISON_PATTERN` and sets its poison bit before the frame
  rejoins the free list. The fill runs outside `g_pfa_lock`: the frame is on
  no list and belongs to nobody. Only frames still at count 0 are inserted
  afterwards.
- **Check before reuse.** Each allocation checks every frame it carved whose
  poison bit is set, outside the lock. If a word differs, the frame was written
  after it was freed, through a mapping that outlived it (#694 was such a
  case). That frame is quarantined, with one log line naming the frame, the
  first differing offset and the value found there. The other frames of the
  run that still hold only this allocation's reference go back to the free
  list, and the allocation repeats. Each repeat
  removes one frame for good, so the loop ends. The writer is not known, so no
  process is blamed.
- **Quarantine.** A quarantined frame has count `PFA_REF_QUARANTINED`. It is
  never on the free list, `pfa_page_in_use` reports it in use, and frees and
  pins of it do nothing. `pfa_quarantined_pages` counts quarantined frames.
- **Violations.** A double free, a pin of a free frame and a pin past 254 are
  handled by origin (`frame_violation.h`):
  - *Kernel context* panics with a `[pfa] BUG:` line, as a broken kernel invariant. That
    covers boot, the scheduler and context switches, IRQ/MSI/NMI handler
    bodies (`cpu_local_t::irq_handler_depth`), the teardown of a reaped
    process, whoever's call reaps it (`kernel_teardown_depth`), kernel worker
    threads, and processes that are critical or not spawned from a package
    image.
  - *Process context* means a host call, IPC request or fault served for a
    package process. The frame is quarantined and the refcount is left
    untouched. The violation ends the free or pin: the frames after it in the
    range are not touched, since a range freed twice may have been handed out
    again in part. One `[pfa] violation:` line names the check, the frame and the
    pid, and the process is killed with exit status `kernel.FRAME_VIOLATION`
    and reason `KILLED`. The kill is deferred, because `process_mark_exited`
    cannot run on the CPU's own process. `syscall_dispatch` yields the
    process's thread instead of returning to it, and the scheduler ends the
    process once the thread is off the CPU, before an enqueue owed to the
    thread is settled. A native EL1 service (TODO #175) and a wasm3 guest,
    whose host calls run in the ring-0 interpreter (TODO #176), are ended only
    when the thread next leaves the CPU on its own.
- "free-extent table full" remains a panic in every context.

---

### Paging Layer

`src/kernel/include/paging.h` is the architecture-neutral page-table interface:
mapping flags are `MEM_REGION_FLAG_*`, never raw page-table bits, and a root
table is an opaque physical address. `src/kernel/arch/x86_64/paging.c`
implements it with x86_64 4-level page tables and CR3 switching. The kernel
virtual layout constants (`KERNEL_HIGHER_HALF_BASE`, the MMIO and WARP linmem
windows) live in `include/arch/x86_64/vm_layout.h`, selected through
`include/arch/vm_layout.h`. `src/kernel/arch/aarch64/paging.c` implements the
same interface with the same slot geometry: a process's root is a TTBR0 table,
the kernel half lives in one TTBR1 table shared by every address space and
never switched, memory types come from `MAIR_EL1` (Device-nGnRE, Normal
write-back) rather than PAT/PCD bits, updates follow break-before-make with
broadcast TLB invalidation, and every root carries an ASID, so a root switch
keeps the other roots' translations ([38-aarch64-platform.md](38-aarch64-platform.md)).
A root is therefore an opaque value, not an address: the frame on x86_64, the
TTBR0 value (frame plus ASID) on aarch64; `paging_root_frame` names its frame.
A mapping removed or changed while another CPU may hold it is dropped
everywhere with `paging_invalidate_range_all` ([28-smp.md](28-smp.md), MM/TLB
Safety Contract). `paging_sync_instruction_cache()`
is the hook code loaders call after writing instructions; it is a no-op on
x86_64 and cleans the data cache and invalidates the instruction cache on
aarch64. The subsections below describe x86_64's tables where they name
PML4/CR3/PAT.

#### Address Space Layout

```
PML4 index  Virtual range                            Use
──────────  ───────────────────────────────────────  ───────────────────────────
1           0x0000008000000000 – 0x000000FFFFFFFFFF  User process regions
256–509     0xFFFF800000000000 – 0xFFFFFEFFFFFFFFFF  WASM linear-memory window
510         0xFFFFFF0000000000 – 0xFFFFFF7FFFFFFFFF  Physmap (all RAM, 512 GiB)
511         0xFFFFFFFF80000000 – 0xFFFFFFFF9FFFFFFF  Kernel image window (512 MB)
```

The same top-level indices hold the same ranges on aarch64, in the shared
TTBR1 table; its image window is `0xFFFFFF8000000000` and 4 GiB
([38-aarch64-platform.md](38-aarch64-platform.md)).

**Physmap.** `KERNEL_PHYSMAP_BASE = 0xFFFFFF0000000000` maps every RAM frame
the UEFI memory map reports (system-memory types, including ACPI reclaim and
NVS; `pfa_for_each_physmap_range`) at `KERNEL_PHYSMAP_BASE + phys`, read/write
and never executable, under every root. `paging_init` builds it: 2 MiB pages
with 4 KiB edges on x86_64, whose page-directory-pointer table every user root
copies by value; 4 KiB pages on aarch64, so a stack-guard unmap never splits a
block. `physmap.h` is the interface: `phys_to_virt`, `virt_to_phys`,
`virt_is_physmap`, `kernel_virt_to_phys`, and `KERNEL_SHARED_VA_MIN`, the
lowest address valid under every root from the start (the stack checks use
it). A frame from the frame allocator is reached through `phys_to_virt`
whatever its address: no allocation carries a ceiling for kernel reach. The
remaining ceilings are hardware ones: DMA below 4 GiB, the transfer-buffer
zone (`WASMOS_BUFFER_PHYS_LIMIT`), `BLOCK_BUFFER_PHYS_LIMIT`, and the
linear-memory and JIT floors. Device memory is not in the physmap.
`mm_physmap_set_exec` makes a run of the physmap executable (4 KiB, RWX) and
back; WARP JIT allocations hold it for their lifetime, because start
functions and JIT wrappers run in ring 0 through the kernel alias.

**Image window.** `KERNEL_HIGHER_HALF_BASE = 0xFFFFFFFF80000000` is the
kernel's link base: the kernel image and its statics live here, and the first
`KERNEL_HIGHER_HALF_WINDOW_BYTES` (512 MB) of physical memory are mapped
here as 2 MB large pages, every memory type, executable. Kernel code reaches
allocated frames through the physmap, never through this window; firmware
memory (ACPI tables, the RSDP) is read through it when it lies inside it
(`firmware_phys_ptr`), because the firmware may type it as reserved, which
the physmap does not map.

`USER_PML4_INDEX = 1` is the single user-space PML4 slot. All user virtual
regions live under this entry.

PML4 entries 256-509 (`WARP_LINMEM_TOP_INDEX`, `WARP_LINMEM_TOP_COUNT`) are the
WASM linear-memory window: 2 GiB per process, supervisor-only
(`linmem_slots.h`). The kernel root owns their page-directory-pointer tables,
made as slots are first used; a user root copies one when a page-table walk or
a kernel page fault meets it missing (`paging_sync_linmem_window`). On aarch64
the same entries of the shared TTBR1 table hold the window.

**Bootstrap.** Before `paging_init`, `entry.S` identity-maps physical
[0, 4 GiB) (`KERNEL_BOOT_IDENTITY_BYTES`), and the loader places the boot_info
run below 4 GiB (`EFI_ALLOCATE_MAX_ADDRESS`). Page tables made before the root
switch, the physmap's own included, come from below the boot mapping; after
it, from anywhere.

#### Page Table Flags

| Flag                 | Bit | Purpose                     |
|----------------------|-----|-----------------------------|
| `PT_FLAG_PRESENT`    | 0   | Page is mapped              |
| `PT_FLAG_WRITE`      | 1   | Writable                    |
| `PT_FLAG_USER`       | 2   | CPL3-accessible             |
| `PT_FLAG_PWT`        | 3   | Write-through (with PCD: UC)|
| `PT_FLAG_PCD`        | 4   | Cache-disable               |
| `PT_FLAG_LARGE_PAGE` | 7   | 2 MB large page (PDE level) |
| `PT_FLAG_NX`         | 63  | No-execute                  |

Callers pass `MEM_REGION_FLAG_*`, never these bits. `MEM_REGION_FLAG_DEVICE`
selects device memory: PCD|PWT, which is UC under the power-on PAT (the kernel
does not reprogram the PAT). The LAPIC, IOAPIC and MMIO scratch windows and the
driver device windows use it.

#### Kernel MMIO Slot

PDPT slot 509 of the shared higher half (`KERNEL_MMIO_PDPT_INDEX`, 1 GiB at
`0xFFFFFFFF40000000`) holds supervisor-only device mappings. Because the
higher-half PDPT is one shared page, a mapping installed there appears under
every CR3. Its lower half carries the GOP framebuffer (`KERNEL_MMIO_FB_VA`).
Its upper half (`KERNEL_MMIO_DEVICE_VA`, 512 MiB) carries the memory-mapped
register windows drivers are granted (doc 10, Register Windows), mapped by
`device_window_map` (`src/kernel/device_window.c`):

- A window is page-aligned, at most `DEVICE_WINDOW_MAX_BYTES` (2 MiB), outside
  system RAM (`pfa_range_overlaps_ram`) and mapped uncached.
- A window is reference-counted: each memory-mapped region of a driver's spawn
  profile holds one reference, and a range inside a live window shares it. The
  capability record owns the references and drops them when the driver is
  reaped (`capability_release_context`). The last release unmaps the window
  and invalidates it on every CPU (`paging_invalidate_range_all`) before its
  table entry and VA span are reused.
- At most `DEVICE_WINDOW_LIMIT` (64) windows are live at once; a new one takes
  the lowest free span.

#### Per-Process CR3

`paging_create_address_space(out_root)` allocates a new PML4 page from any
frame (`pfa_alloc_pages`) and copies PML4[511] (the image window) and
PML4[510] (the physmap) from the kernel root, giving every process the same
kernel mappings.

`paging_clone_low_slot_in_root(root)` copies the low slot from the current
root into the new root. PML4[0] (bootstrap identity map) is also
cloned initially for early kernel-mode processes.

`paging_strip_low_slot_in_root(root)` removes PML4[0] before a process
enters CPL3. This is part of the ring3 hardening path.

The low-slot copy is the root's own at every table level, so stripping it, or
destroying a root that still has it, frees every table frame beneath it as
well as the slot's top table; only a table frame identical to the kernel
root's at the same index is skipped, as shared. Leaf frames are never freed
there: in the low slot they are the kernel's identity map.

`paging_verify_user_root(root, log)` / `paging_verify_user_root_no_low_slot`
enforce allowed PML4 slot constraints: only slots 0 (kernel bootstrap,
pre-strip), 1 (user), 510 (physmap, identical to the kernel root's), 511
(image window) and the linear-memory window's entries, each absent or
identical to the kernel root's, are permitted. Any other
populated slot is a verification failure.

#### W^X Enforcement

`mm_region_flags_valid` rejects any region with `USER | WRITE | EXEC`
simultaneously. This is checked at `mm_context_add_region_slot` time, so
no writable-executable user mapping can be registered.

The physmap is never executable, except the runs `mm_physmap_set_exec` marks
for WARP JIT allocations, which are RWX for their lifetime. The image window
is executable over its whole span.

---

### Memory Contexts

`src/kernel/memory.c` wraps the PFA and paging layers into per-process
memory contexts.

#### `mm_context_t`

```c
typedef struct {
    uint32_t id;              // context identity (== pid at creation)
    uint64_t root_table;      // physical address of PML4
    uint64_t next_shared_base; // advance pointer for MEM_REGION_SHARED mappings
    uint32_t region_count;
    list_t   regions;         // list of mem_region_t
    ksync_spinlock_t regions_lock; // serialises regions and region_count
} mm_context_t;
```

`regions_lock` guards every walk and change of a context's regions. A thread
of the process can fault on one CPU while another grows or rebinds its linear
memory on another, so the fault path holds the lock from the region lookup
through the mapping, and the rebind and bind paths hold it across their unmap,
free and update: a fault never maps a page computed from one binding's bounds
and another's backing, nor a backing a rebind has freed
(`tests/unit/test_mm_regions.c`). Readers outside `memory.c` take copies
(`mm_context_region_for_type`, `mm_context_region_at`). It is a leaf lock;
paging takes its own beneath it.

The global context list (`g_contexts`) grows in chunks of 16. The root
context (`g_root_ctx`, id=0) is static and not in the dynamic list.
`MM_MAX_CONTEXTS = 128` is a legacy guard constant; the list itself has no
hard cap.

#### Context Lifecycle

`mm_context_create(id)` allocates a fresh address space and seeds it with
three regions:

| Region type              | Pages | Flags    |
|--------------------------|-------|----------|
| `MEM_REGION_WASM_LINEAR` | 16    | R+W+User |
| `MEM_REGION_STACK`       | 2     | R+W+User |
| `MEM_REGION_HEAP`        | 4     | R+W+User |

After region creation, `paging_verify_user_root` is called. Creation fails
and all resources are released if verification fails.

`mm_context_destroy(id)` releases all region physical pages (unpin shared
regions; free owned regions), destroys the address space, and removes the
context from the list.

---

### User Virtual Address Space Layout

The following fixed bases are defined in `memory.c`:

| Symbol                | Address              | Region type                           |
|-----------------------|----------------------|---------------------------------------|
| `MM_USER_LINEAR_BASE` | `0x0000008000000000` | `MEM_REGION_WASM_LINEAR`              |
| `MM_USER_STACK_BASE`  | `0x0000008100000000` | `MEM_REGION_STACK`                    |
| `MM_USER_HEAP_BASE`   | `0x0000008200000000` | `MEM_REGION_HEAP`                     |
| `MM_USER_IPC_BASE`    | `0x0000008300000000` | `MEM_REGION_IPC`                      |
| `MM_USER_DEVICE_BASE` | `0x0000008400000000` | `MEM_REGION_DEVICE`                   |
| `MM_USER_SHARED_BASE` | `0x0000008500000000` | `MEM_REGION_SHARED` (advance pointer) |

Each type gets exactly one base address within the canonical user range under
PML4[1]. `MEM_REGION_SHARED` uses `ctx->next_shared_base` as an advancing
pointer, allocating each new shared mapping at the next available address
without reuse.

#### `mem_region_t`

```c
typedef struct {
    uint64_t base;       // virtual start address
    uint64_t phys_base;  // physical backing start (0 if not yet faulted in)
    uint64_t size;       // bytes
    uint32_t flags;      // MEM_REGION_FLAG_{READ,WRITE,EXEC,USER}
    mem_region_type_t type;
    uint32_t shared_id;  // valid only for MEM_REGION_SHARED
} mem_region_t;
```

#### Demand Mapping and Page Fault Handling

`mm_handle_page_fault(context_id, addr, access, out_mapped_base)`:

`access` is an `MM_FAULT_*` mask (`memory.h`): present, write, user, exec. The
architecture's exception handler decodes it from its fault syndrome (x86_64: the
`#PF` error code, in `x86_pf_access`); nothing above the arch layer sees the raw
syndrome, and the memory service's `IPC_MEM_FAULT` carries the mask in `arg2`.

1. Rejects `MM_FAULT_PRESENT` faults (protection violation, not absence).
2. Takes the context's `regions_lock`, held through step 5, and finds the
   containing `mem_region_t` for `addr`.
3. Checks the user/write/exec bits against region flags.
4. Computes `phys_page = region->phys_base + (page_base − region->base)`.
5. Calls `paging_map_4k_in_root(ctx->root_table, page_base, phys_page, flags)`.

This is a demand-mapping model: physical pages are allocated at region
creation (`mm_context_alloc_region`) but not mapped into the page table
until a fault fires. The fault handler wires the specific page on demand.

---

### Shared Memory

`mm_shared_region_t` in `memory.c` is the kernel-managed shared memory object:

```c
typedef struct {
    uint32_t id;
    uint32_t owner_context_id;
    uint32_t refcount;
    uint64_t base;                      // physical base
    uint64_t pages;
    uint32_t flags;
    uint32_t grant_contexts[MM_MAX_SHARED_GRANTS]; // 8 grantees
    uint8_t  grant_count;
} mm_shared_region_t;
```

Global limits: `MM_MAX_SHARED = 16` regions; `MM_MAX_SHARED_GRANTS = 8`
grantees per region. The shared list is a `list_t` initialized to a starting
chunk of 16.

#### Lifecycle

| Function                                                  | Effect                                                                              |
|-----------------------------------------------------------|-------------------------------------------------------------------------------------|
| `mm_shared_create(owner, pages, flags, out_id, out_base)` | Allocates physical pages with `pfa_alloc_pages`; initial refcount=0                 |
| `mm_shared_grant(owner, id, target)`                      | Adds `target` to grantee list; owner-restricted                                     |
| `mm_shared_revoke(owner, id, target)`                     | Removes `target`; owner-restricted                                                  |
| `mm_shared_map(ctx, id, flags, out_base)`                 | Increments refcount; pins pages; advances `ctx->next_shared_base`; registers region |
| `mm_shared_unmap(ctx, id)`                                | Removes region from context; releases pin; decrements refcount                      |
| `mm_shared_retain(owner, id)`                             | Increments refcount (caller must have access)                                       |
| `mm_shared_release(owner, id)`                            | Decrements refcount; frees physical pages if refcount reaches 0                     |
| `mm_shared_get_phys(owner, id, out_base, out_pages)`      | Returns physical address of a shared region                                         |

Context 0 (kernel) bypasses the owner/grantee access check and can operate on
any region. All other callers must be the owner or an explicit grantee.

`mm_shared_map` calls `pfa_pin_pages` to increment the refcount on the
physical pages, preventing `pfa_free_pages` from returning them to the free
pool while they remain mapped. `mm_shared_unmap` calls `pfa_free_pages` to
release the pin before decrementing the shared region's logical refcount.

---

### Pinned VA Arena (buffer overlays, rings, and any stable mapping)

**Linear memory above a WASM process's formal size is where pinned mappings
go**: every mapping that must keep a stable virtual address for its lifetime
lands there. Consumers include all transfer-buffer overlays (compositor framebuffer
and backbuffer, font-service font data, GFX window surfaces), the per-socket
network ring buffers
([Networking → Socket Data Plane](architecture/22-networking-virtio-net-and-stack.md)),
and any future pinned mapping. The common requirement is that **both endpoints
reference the same physical pages for the whole lifetime of the mapping**: a
one-shot copy tolerates a mapping that moves between calls; a persistent shared
mapping does not. This invariant makes that safe:

> Any pinned mapping exposed to a WASM process is placed in memory the guest's
> own allocator can never be handed: **above the process's formal linear-memory
> size** (what `memory.size` reports), after which the mapper extends the
> formal size over it, or in a free part of the process's **window arena**. It
> is backed by dedicated physical pages, with PTEs **established once and owned
> solely by the transfer-buffer mapper** — never touched by the linear-memory
> grow/relocation path. Nothing `memory.grow` handed to the guest is ever a
> window: the guest's allocator gets memory only from `memory.grow`, which
> returns pages above the formal size at that moment
> (`src/libc/src/stdlib.c`), so every page the guest ever received lies below
> the formal size as it stood before any window placed above it.
>
> The **window arena** is the linear memory a placement extended the formal
> size over (`linmem_window_arena.h`, recorded per process). No `memory.grow`
> ever returns it, so a window unmapped there leaves a gap only windows use,
> and a placement takes the lowest free spot in the arena before it extends
> the formal size again. A window remapped as it resizes (a libui surface: the
> new one is mapped before the old one is unmapped) therefore alternates
> between two spots instead of climbing the reservation until a map fails
> (#418). Both runtimes place this way: `warp_linmem_place_phys`
> (`src/kernel/warp/link.cpp`) and `wasm_linmem_place_overlay`
> (`src/kernel/wasm3/link.c`); `tests/test_xfer_map_churn.py` pins it for bare
maps and `tests/test_window_resize_churn.py` for a resizing libui window.

Three failure modes this rules out, each a consequence of a mapping that changes
underneath a holder while the physical pages it referenced stay live elsewhere:

1. **Relocation.** If the runtime grows linear memory by realloc-and-copy, the
   physical pages behind a given offset change and any holder of the old pages
   is silently stale. Fixed by a **non-relocating, demand-committed** backing
   (reserve VA up front, commit pages in place). For WARP this is the 4 GiB
   reserve-and-commit rework
   ([WARP Ring3 → §15](architecture/31-warp-ring3-implementation.md#15--linear-memory-reserve-and-commit-no-relocation));
   wasm3 must satisfy the same invariant through its own linear-region backing.
2. **Zone overlap.** Two logically distinct regions sharing a physical window
   (the historical overlay-vs-linmem aliasing). Avoided by disjoint VA *and* PA
   ranges — trivially affordable in the 48-bit user VA space.
3. **Multi-alias desync.** The same page mapped twice, with one alias repointed
   while the other is still used. Avoided by giving the shared window a **single
   PTE owner** (the overlay mapper), never co-managed with the grow path.

The one genuine constraint — not self-inflicted — is that a WASM process can
only dereference addresses inside its own linear memory, so the shared window
must live *within* that offset space. The invariant is one-sided: a **native**
peer (e.g. `net-stack`) has a normal address space and maps the same physical
pages at any stable VA, so all mapping volatility is on the WASM side.

Correct memory ordering (release/acquire on the ring indices) is a *separate*
requirement layered on top; it governs visibility ordering of accesses to a
correctly mapped page and does nothing if the page itself moved.

In a WASM guest that ordering comes only from **atomic** accesses to the ring
indices. Guests are compiled with WebAssembly atomics (`-matomics` for C,
`-mcpu generic+atomics` for Zig), and both runtimes execute the threads
proposal's `atomic.fence` and the `i32.atomic.load`/`.load8_u`/`.load16_u` and
`i32.atomic.store`/`.store8`/`.store16` forms. All of them are sequentially
consistent, and a misaligned access traps. A fence orders nothing on its own:
the wasm memory model orders fences only against atomics, and the Binaryen pass
clang runs after every guest link deletes them. So a publisher release-stores
the index and a consumer acquire-loads it (`wasmos/vring.h`,
`wasmos/ringbuf.h`). Atomic read-modify-write forms are not executed by either
runtime, and a module containing one fails to compile when it is spawned.

---

### User-Pointer Copy

`mm_copy_from_user` and `mm_copy_to_user` are the only safe paths for reading
or writing user-space memory from kernel code. They perform a CR3-switch-
around-copy using a 256-byte bounce buffer to keep kernel accesses under
kernel CR3 at all times.

#### Copy Protocol

1. Validate arguments (non-null, non-zero context, non-zero addresses).
2. `mm_ensure_user_range_mapped`: walks the range page by page, finding each
   region and calling `paging_map_4k_in_root` on any unmapped pages. This
   demand-maps the full range before the CR3 switch so the copy never takes
   a page fault mid-transfer.
3. If current RSP is below `KERNEL_SHARED_VA_MIN` (bootstrap path), execute
   on the dedicated 8 KB `g_mm_copy_stack` to avoid aliasing issues.
4. Per-chunk loop (256 bytes per iteration):
   - `mm_copy_from_user`: `switch_root(user_root)` → `memcpy(bounce, user_src, n)` → `switch_root(prev_root)` → `memcpy(dst, bounce, n)`
   - `mm_copy_to_user`: `memcpy(bounce, src, n)` → `switch_root(user_root)` → `memcpy(user_dst, bounce, n)` → `switch_root(prev_root)`
5. If `switch_root(prev_root)` fails after a user CR3 was loaded, the copy
   halts (`for(;;){}`) because it cannot safely return with the CPU still
   under the user page table.

`mm_user_range_permitted(context_id, addr, size, needed_flags)` is a pure
permission check (no mapping) used by syscall entry paths that need to
validate a user pointer before acting on it.

`mm_context_map_physical(context_id, virt, phys, size, flags)` maps a
physical device memory range (e.g., GOP framebuffer) into a context's
`MEM_REGION_WASM_LINEAR` window. Validates alignment (4KB), size, and that
the virtual range fits within the existing linear region.

---

### WASM Linear Memory: Unified Ownership (implemented)

Earlier runtime implementations represented linear memory in more than one
place, allowing the same offset to resolve to different physical pages:

- **wasm3 (historical).** The interpreter executed loads and stores against its own
  heap-backed block (the *host view*), while the process
  `MEM_REGION_WASM_LINEAR` mapping (the *user view*, validated by
  `mm_copy_*_user`) is a separate description of the same address range. Startup
  layout and `m3_ResizeMemory()` growth can leave the two describing different
  physical backings.
- **WARP (historical).** Growth reallocated and copied the backing (see
  [WARP Ring3 → §15](architecture/31-warp-ring3-implementation.md#15--linear-memory-reserve-and-commit-no-relocation)),
  after which the ring-3 mapper remaps the user window to the new pages.

The wasm3 divergence previously required
`wasm_copy_to_user_sync_views` / `wasm_copy_from_user_sync_views` in
`src/kernel/wasm3/link.c`. Those helpers copied writes to both views and used
the interpreter block as the authoritative read view. They were removed with
the unified backing model.

**Implemented model.** Each module has a single **non-relocating** backing that
every view references:

- Reserve the full WASM32 4 GiB linear-memory VA up front; demand-commit pages
  in place; never relocate (the reserve-and-commit model shared with WARP).
- The interpreter's block and `MEM_REGION_WASM_LINEAR` describe the **same
  physical pages** for the module's lifetime, so `mm_copy_*_user` is the single
  source of truth.
- The pinned-VA arena (above) occupies the top of the window; heap and data
  commit from the bottom.

With unified ownership, `mm_copy_*_user` is the sole copy path. The redundant
host-view write and read-side reconciliation are absent from the implementation.

---

### Slab Allocator

`src/kernel/slab.c` provides a minimal fixed-size slab for small kernel
objects. It is optional infrastructure alongside the main static-table
allocation patterns.

**Three size classes:**

| Class | Object size | Slots | BSS usage |
|-------|-------------|-------|-----------|
| 0     | 32 B        | 128   | 4 KB      |
| 1     | 64 B        | 128   | 8 KB      |
| 2     | 128 B       | 96    | 12 KB     |

Total BSS: ~24 KB.

Each allocation prepends a 4-byte `slab_header_t` (magic `0x51AB` + class
index). `kalloc_small(size)` selects the smallest class where
`size + sizeof(slab_header_t) ≤ chunk_size`. Returns null if the class free
list is empty or if no class fits.

`kfree_small(ptr)` validates the magic and class index before pushing the
chunk back to its free list. Invalid magic or out-of-range class index is
silently dropped. The slab is guarded by `g_slab_lock`, so `kalloc_small` /
`kfree_small` are SMP-safe and process-independent.

#### kmem: kernel container allocator

`src/kernel/kmem.c` is the allocator for generic kernel container metadata —
the nodes of `hashmap.c` and of the shared `list` and `idtable` containers
(`src/shared`, through their `container_alloc` hook; e.g. the xfer-buffer
registry's object and borrow lists). It allocates from the global slab (`kalloc_small` /
`kfree_small`) with a fixed early-boot arena as a fallback for allocations that
happen before `slab_init()` or when a class is exhausted.

kmem must **not** use the plain libc `malloc`/`free`: on the wasm3 backend the
kernel `malloc` (`wasm3/shim.c`) is *per-process* (routed by the CPU-local bound
pid via `g_wasm3_heaps[]`) and is reclaimed when that process is reaped, so
kernel-global container nodes allocated from it would dangle. The slab and arena
are process-independent, matching the WARP backend where `malloc` already
forwards to `kalloc_small`. (This was the cause of a wasm3 SMP triple fault
during process reap; see `docs/STATUS.md`.)

---

### Known Constraints

**The aarch64 physmap's tables come from below 4 GiB.** It maps RAM with
4 KiB pages, about 2 MiB of tables per GiB, all allocated before the TTBR1
switch from below the boot window; a guest with hundreds of GiB fails
`paging_init` (#712).

**No intent-based allocation API exists yet.** All callers embed the
physical-address ceiling directly. Adding or changing the constraint requires
finding all call sites.

**`mm_context_create` always allocates three fixed regions.** A WASM process
that never uses its stack or heap base still consumes physical pages for them
at context creation time. Region size is not currently configurable from
WASMOS-APP metadata.

**`MM_MAX_SHARED = 16` limits shared regions globally.** The compositor and
graphics stack allocate one shared buffer per window. Under high window
counts this cap may be reached. The list implementation can grow beyond 16
but the `mm_shared_create` search loop iterates at most `MM_MAX_SHARED`
times before giving up.

---

### Migration Plan

The migration toward a fully intent-based, DMA-decoupled allocator is
tracked in three phases:

#### Phase 1 — Allocation-Class API

Introduce typed intent: `MM_ALLOC_STACK`, `MM_ALLOC_PGTABLE`,
`MM_ALLOC_DMA32`, `MM_ALLOC_GENERIC`. Route existing
`pfa_alloc_pages_below` callers through intent APIs. Initial behavior is
identical; the benefit is a single location where allocation policy is
changed rather than scattered literals.

Deliverable: no `pfa_alloc_pages_below` call sites with embedded policy
literals; all policy lives in the intent dispatch table.

#### Phase 2 — Decouple Kernel-Internal Allocations from DMA32 (done, #711)

Migrate kernel stacks and page-table page allocations off the
`below-512MB` constraint. Only paths with a genuine hardware DMA
requirement (virtio queues, DMA descriptors) remain constrained to low
addresses. Everything else uses `pfa_alloc_pages` (unconstrained).

Deliverable: high-spawn workloads do not fail due to low-zone exhaustion.

Kernel stacks, page tables, slab and kmem frames come from `pfa_alloc_pages`.

#### Phase 3 — Kernel Virtual Reachability Upgrade (done, #711)

Path A, a full physmap of all RAM (Address Space Layout above), was chosen
over a bounded on-demand `kmap` cache (#180). Every RAM frame has a stable
kernel alias, and no allocation carries a ceiling for kernel reach.

Deliverable: kernel can operate on arbitrary physical pages without any
`below-X` ceiling.

---

### Open Design Decisions

- **Shared region limit** (`MM_MAX_SHARED`): fixed cap vs. dynamic list with
  no global cap.
- **Region sizing at context create**: whether WASMOS-APP metadata should
  control initial region pages rather than the fixed defaults (16/2/4).
- **Resident vs. committed**: `process_stats_t` reports committed memory --
  linear-memory pages each runtime committed (`wasm_runtime_mem_usage`), kernel
  stacks, and the runtime's per-pid allocations plus the package image -- never
  reserved VA, so the WARP 4 GiB reserve-and-commit linear memory
  ([WARP Ring3 → §15.4](architecture/31-warp-ring3-implementation.md#154--accounting-impact-ps))
  does not inflate it. Every committed page is backed, so committed equals
  resident until something is paged out. Page-table frames are not counted.
