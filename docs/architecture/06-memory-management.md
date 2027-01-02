## Memory Management

> **Documentation status: Mixed reference and proposal.** Existing allocators,
> mappings, and linear-memory behavior are reference material; migration phases
> and open decisions are future work.

This document covers the WASMOS kernel memory subsystem in full implementation
detail: the physical frame allocator, the paging layer, memory contexts,
the user virtual address space layout, pinned buffer windows, kernel access to
user memory,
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

The kernel image is carved out of the free list via `reserve_range(__kernel_start
- KERNEL_HIGHER_HALF_BASE, __kernel_end - __kernel_start)` after the EFI map is
scanned, and so is the AP trampoline page at `0x1000`. The linker symbols are
higher-half virtual addresses and the free list holds physical extents, so the
start is converted to physical; unconverted, the reservation overlaps nothing.
It reaches `__kernel_end` (`== __stack_top`), not the end of `.bss`: the BSP
boot stack past `.bss` belongs to no `PT_LOAD`, the firmware reports its frames
as conventional memory, and the allocator would otherwise hand out the stack
the kernel is running on (`pfa_init`, `physmem.c`). Every EFI descriptor is examined.

#### System-RAM Gate

`pfa_range_overlaps_ram(base, length)` is the test that keeps a device mapping
off system memory: `kernel_device_map` and the boot console mapping on aarch64,
driver device windows (`device_window_map`) and `mmio_write32_phys`. It answers
from the physmap's own definition of RAM, every run
`pfa_for_each_physmap_range` yields (all system-memory types, loader,
runtime-services, ACPI reclaim/NVS and persistent memory included, adjacent
descriptors merged), because the physmap maps all of it below
`KERNEL_PHYSMAP_BYTES` Normal write-back and a Device or uncached alias of it
would carry conflicting attributes. RAM above that bound counts as well.
`pfa_init` records those runs once, after the free list has its final table,
in a table sized by a first walk over the same map and allocated inside the
bootstrap window, so no run is dropped however many the map holds; a table
that cannot be allocated halts boot. `pfa_tables_to_physmap` re-points it with
the allocator's other tables, and it is read without the lock afterwards.
Because it answers from the original map, not the free list, a frame handed out still
counts as RAM. The gate fails closed: a wrapping range and a map that was never
parsed or holds no RAM report an overlap.

#### Reference Count Array

A byte-per-page refcount array tracks allocation state:

- **Bootstrap:** `g_refcount_static[16384]` in BSS covers the first 64 MB
  (16384 × 4KB = 64 MB, consuming 16 KB of BSS).
- **Upgrade:** `pfa_upgrade_refcount()` allocates a dynamic array sized to
  `max_physical_address / 4096` pages from the just-initialized free list,
  copies the static data, and switches `g_refcount` to the dynamic array.
  Halts on upgrade failure.
- **Placement:** `pfa_init` runs before `paging_init` builds the physmap, when
  the only alias of physical memory at `KERNEL_HIGHER_HALF_BASE` is `entry.S`'s
  bootstrap window over the first `KERNEL_BOOTSTRAP_WINDOW_BYTES` (64 MiB on
  x86_64, 4 GiB on aarch64). The refcount array, the free-extent table and
  the RAM-run table (§System-RAM Gate) are written through that alias, so all
  three are allocated below it; a window that cannot hold them halts boot
  rather than faulting. `paging_init`'s root maps only the kernel image there,
  so right after the switch, before the next allocation,
  `pfa_tables_to_physmap` re-points the tables (and the poison bitmap beside
  the refcount array) at their physmap addresses. On aarch64 the physmap
  covers the RAM below the window from the switch on and the rest only once
  `paging_init` has extended it (§Address Space Layout, Bootstrap), so the
  tables are reachable at once.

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
| `pfa_alloc_pages_above(n, min_addr)` | First-fit at or above `min_addr`                                           |
| `pfa_alloc_pages_between(n, min, max)` | First-fit within `[min, max)`; may carve from the front, back, or middle of an extent |
| `pfa_free_pages(base, n)`            | Decrements refcount; pages reaching 0 are re-inserted sorted and coalesced |
| `pfa_pin_pages(base, n)`             | Increments refcount (transfer-buffer CPU windows, linear-memory aliases, block-buffer windows, the package image) |
| `pfa_try_pin_page(phys)`             | Increments one frame's refcount if it can carry a reference, decided under one lock hold; returns 0 without a violation for an untracked, free, quarantined or full (254) frame (the user-memory accessor; borrow-side DMA mappings and transfer-buffer copies, page by page, all or none) |

Every allocator returns 0 on failure.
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
    thread is settled. A native EL1 service (TODO #175) is ended only when the
    thread next leaves the CPU on its own.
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
511         0xFFFFFFFF40000000 – 0xFFFFFFFF7FFFFFFF  Kernel MMIO slot (below)
511         0xFFFFFFFF80000000 + image load address    Kernel image, by section
```

The same top-level indices hold the same ranges on aarch64, in the shared
TTBR1 table. Its slot 511 starts at `0xFFFFFF8000000000`
(`KERNEL_HIGHER_HALF_BASE`) and holds, by level-1 entry: the kernel image at
its base plus its load address, the EFI runtime span (`KERNEL_EFI_RUNTIME_VA`,
`0xFFFFFF9000000000`, 64 GiB), the platform-device span
(`KERNEL_DEVICE_MAP_VA`, `0xFFFFFFA000000000`, 128 GiB), and the framebuffer,
ECAM and driver device-window spans from `0xFFFFFFC000000000`
([38-aarch64-platform.md](38-aarch64-platform.md)).

**Physmap.** `KERNEL_PHYSMAP_BASE = 0xFFFFFF0000000000` maps every RAM frame
the UEFI memory map reports (system-memory types, including ACPI reclaim and
NVS; `pfa_for_each_physmap_range`) at `KERNEL_PHYSMAP_BASE + phys`, read/write
and never executable, under every root. `paging_init` builds it: 2 MiB pages
with 4 KiB edges on x86_64, whose page-directory-pointer table every user root
copies by value; 4 KiB pages on aarch64, so a stack-guard unmap never splits a
block. At 2 MiB of tables per GiB of RAM, the aarch64 physmap takes its tables
from the RAM it maps: `paging_init` maps the RAM below the bootstrap window
before the TTBR1 switch, with tables from there, and the RAM above it right
after the switch, through the physmap itself. A table's frame comes from
the part of its run already mapped when that part has a free frame, and from
below the bootstrap window otherwise: a run's first tables, and any table whose
mapped span has none (runtime, ACPI and persistent-memory runs are not on the
free list). A frame that cannot be allocated after the switch panics
(`physmap_extend_failed`) (Bootstrap below). `physmap.h` is
the interface: `phys_to_virt`, `virt_to_phys`, `virt_is_physmap`,
`kernel_virt_to_phys`, and `KERNEL_SHARED_VA_MIN`, the
lowest address valid under every root from the start (the stack checks use
it). A frame from the frame allocator is reached through `phys_to_virt`
whatever its address: no allocation carries a ceiling for kernel reach. The
remaining limits are ceilings for device reach -- driver DMA regions below 2 GiB
(`dma_region_reserve`), `BLOCK_BUFFER_PHYS_LIMIT` (2 GiB) -- and two floors:
linear memory from `WASMOS_BUFFER_PHYS_LIMIT` (64 MiB) up, and WARP JIT code from
`WARP_JIT_PHYS_MIN` (256 MiB) up. Transfer-buffer backing has neither. Device memory is not in the physmap.
The physmap is read/write and never executable: WARP writes JIT code through
it, and the code runs only in ring 3, through the user mapping.

**Kernel image.** `KERNEL_HIGHER_HALF_BASE` (`0xFFFFFFFF80000000` on x86_64,
`0xFFFFFF8000000000` on aarch64) is the kernel's link base: the image is linked
at the base plus its physical load address, and `paging_init` maps exactly the
image there and nothing else, as 4 KiB pages by section (`linker.ld`):

| Range                                              | Sections                               | Access                     |
|----------------------------------------------------|----------------------------------------|----------------------------|
| `__kernel_start` – `__kernel_rodata_start`         | `.text`                                | read-only, executable      |
| `__kernel_rodata_start` – `__kernel_data_start`    | `.rodata`, `.eh_frame`, except tables, `.init_array` | read-only, never executable |
| `__kernel_data_start` – `__kernel_end`             | `.data`, `.bss`, boot stack            | read/write, never executable |

None of it is user-accessible; on aarch64 `.text` is executable at EL1 only.
Any VA at the base other than the image's pages is unmapped, so
`KERNEL_HIGHER_HALF_BASE + phys` is not an alias of a frame: kernel code
reaches frames through the physmap, devices through their own spans (the
Kernel MMIO Slot below; on aarch64 `kernel_device_map`), and firmware memory
through `firmware_map` (`firmware_table.h`). `firmware_map` returns the
physmap address of firmware memory and maps any page the physmap lacks there
on first use -- the firmware may type an ACPI table as reserved, which the
physmap does not map -- read-only and never executable; `firmware_table_map`
sizes the mapping from an ACPI table's header and refuses a length over
`FIRMWARE_TABLE_MAX_BYTES` (16 MiB) with only the header mapped, so a corrupt
header cannot pull gigabytes of physical space into the physmap.
`tests/test_kernel_wx.py` checks the image's permissions at run time: a store
to `.text` and a fetch from an allocated frame's physmap or
`KERNEL_HIGHER_HALF_BASE + phys` alias all fault (boot option
`debug.protection_test`).

`USER_PML4_INDEX = 1` is the single user-space PML4 slot. All user virtual
regions live under this entry.

PML4 entries 256-509 (`WARP_LINMEM_TOP_INDEX`, `WARP_LINMEM_TOP_COUNT`) are the
WASM linear-memory window: 2 GiB per process, supervisor-only
(`linmem_slots.h`). The kernel root owns their page-directory-pointer tables,
made as slots are first used; a user root copies one when a page-table walk or
a kernel page fault meets it missing (`paging_sync_linmem_window`). On aarch64
the same entries of the shared TTBR1 table hold the window.

**Bootstrap.** Before `paging_init`, `entry.S` identity-maps physical
[0, 4 GiB) (`KERNEL_BOOT_IDENTITY_BYTES`) and maps a bootstrap window of
physical [0, `KERNEL_BOOTSTRAP_WINDOW_BYTES`) at `KERNEL_HIGHER_HALF_BASE`
(64 MiB on x86_64; 4 GiB on aarch64, whose first GiB,
`KERNEL_BOOTSTRAP_DEVICE_BYTES`, is Device-nGnRE for the early console). The
loader places the boot_info run below 4 GiB (`EFI_ALLOCATE_MAX_ADDRESS`). Page
tables made before the root switch come from below the boot mapping; after
it, from RAM the physmap maps below `KERNEL_PHYSMAP_BYTES`. The bootstrap
window ends with the root switch. On aarch64 the physmap covers only the RAM
below the bootstrap window at the switch, and extends over the rest right after.
The console UART is mapped in the new tables before the switch and handed its
new VA as the first step after it (`map_boot_console`). The frame allocator's
tables, which `pfa_init` placed below the window, move to the physmap next
(`pfa_tables_to_physmap`). Then, still in `paging_init` on the boot CPU, before
anything else allocates and before any other CPU starts, the physmap extends
over the RAM at and above the window through itself. Its new tables come from
the RAM it has just mapped, the first ones of each run from below the window,
and its leaves only go from invalid to valid, so no TLB maintenance is needed.
Until the extension ends, the kernel reaches no RAM above the window: the
memory map is read through the identity map, and the boot_info shadow is built
after `mm_init`.

#### Page Table Flags

| Flag                 | Bit | Purpose                     |
|----------------------|-----|-----------------------------|
| `PT_FLAG_PRESENT`    | 0   | Page is mapped              |
| `PT_FLAG_WRITE`      | 1   | Writable                    |
| `PT_FLAG_USER`       | 2   | CPL3-accessible             |
| `PT_FLAG_PWT`        | 3   | Write-through (with PCD: UC)|
| `PT_FLAG_PCD`        | 4   | Cache-disable               |
| `PT_FLAG_ACCESSED`   | 5   | Page was accessed           |
| `PT_FLAG_LARGE_PAGE` | 7   | 2 MB large page (PDE level) |
| `PT_FLAG_NX`         | 63  | No-execute                  |

Callers pass `MEM_REGION_FLAG_*`, never these bits. `MEM_REGION_FLAG_DEVICE`
selects device memory: PCD|PWT, which is UC under the power-on PAT (the kernel
does not reprogram the PAT). The LAPIC, IOAPIC and MMIO scratch pages and the
driver device windows use it.

#### Kernel MMIO Slot

PDPT slot 509 of the shared higher half (`KERNEL_MMIO_PDPT_INDEX`, 1 GiB at
`0xFFFFFFFF40000000`) holds supervisor-only device mappings. Because the
higher-half PDPT is one shared page, a mapping installed there appears under
every CR3. Its lower half carries the GOP framebuffer (`KERNEL_MMIO_FB_VA`). The last
2 MiB hold the kernel's fixed device pages: the LAPIC (`KERNEL_MMIO_LAPIC_VA`,
`0xFFFFFFFF7FE00000`), the IOAPIC (`KERNEL_MMIO_IOAPIC_VA`) and the MMIO
scratch page (`KERNEL_MMIO_SCRATCH_VA`). Between them
(`KERNEL_MMIO_DEVICE_VA`, 510 MiB) lie the memory-mapped register windows
drivers are granted (doc 10, Register Windows), mapped by `device_window_map`
(`src/kernel/device_window.c`):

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
frame (`pfa_alloc_pages`) and copies three kernel ranges by value from the kernel
root: PML4[511] (the kernel image and MMIO slot), PML4[510] (the physmap), and the
linear-memory window entries (256–509) the kernel root has so far. Slot 1 (user)
starts empty, and so does slot 0, since `IDENTITY_PD_COUNT` is 0.

`paging_clone_low_slot_in_root(root)` gives the new root a private deep copy of
the kernel root's PML4[0] (the bootstrap identity map): fresh PDPT, PD, and PT
frames, with 2 MiB leaf entries copied verbatim. It touches no other slot.
Process spawn calls it, because an early kernel-mode process runs through that
map.

`paging_strip_low_slot_in_root(root)` removes PML4[0] before a process
enters CPL3 (`process_set_user_entry`). This is part of the ring3 hardening path.

The low-slot copy is the root's own at every table level, so stripping it, or
destroying a root that still has it, frees every table frame beneath it as
well as the slot's top table; only a table frame identical to the kernel
root's at the same index is skipped, as shared. Leaf frames are never freed
there: in the low slot they are the kernel's identity map.

`paging_verify_user_root(root, log)` / `paging_verify_user_root_no_low_slot`
enforce allowed PML4 slot constraints: only slots 0 (kernel bootstrap,
pre-strip), 1 (user), 510 (physmap, identical to the kernel root's), 511
(kernel image and MMIO slot) and the linear-memory window's entries, each
absent or identical to the kernel root's, are permitted; inside slot 511 the
image's page directory may be present only over the entries that cover the
image. Any other populated slot is a verification failure.

#### W^X Enforcement

`mm_region_flags_valid` rejects any region with `USER | WRITE | EXEC`
simultaneously. This is checked at `mm_context_add_region_slot` time and again in
`mm_context_map_physical`; `paging_map_4k_in_root` refuses the combination too, so
no writable-executable user mapping can be registered or installed.

The physmap is never executable, WARP JIT allocations included. The kernel
image is mapped by section: only `.text` is executable, and it is read-only;
`.rodata` is read-only; `.data`, `.bss` and the boot stack are never
executable (Address Space Layout). On x86_64 CR0.WP makes the read-only pages
read-only to the kernel too. The aarch64 EFI runtime span maps runtime data
never executable; runtime code stays writable and executable until the EFI
Memory Attributes Table is read (doc 04, #1326).

---

### Memory Contexts

`src/kernel/memory.c` wraps the PFA and paging layers into per-process
memory contexts.

#### `mm_context_t`

```c
typedef struct {
    uint32_t id;              // context identity (== pid at creation)
    uint64_t root_table;      // physical address of PML4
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
(`mm_context_region_for_type`, `mm_context_region_at`). Paging, the slab, and the
frame allocator take their own locks beneath it
([LOCK_HIERARCHY.md](../LOCK_HIERARCHY.md)).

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

The root context (id 0) is seeded separately, with supervisor-only regions:
linear 16 pages, stack 4, heap 8, IPC 2, and device 2.

After region creation, `paging_verify_user_root` is called. Creation fails
and all resources are released if verification fails.

`mm_context_destroy(id)` frees the backing pages of every region not marked
`MEM_REGION_FLAG_PHYS_EXTERNAL`, destroys the address space, and removes the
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

Each type gets exactly one base address within the canonical user range under
PML4[1]. `MEM_REGION_CODE` has no base of its own and cannot be allocated this
way.

Two windows above them hold regions placed at run time for a native ring-3
process (`memory.h`):

| Symbol                     | Address              | Size  | Holds                                   |
|----------------------------|----------------------|-------|-----------------------------------------|
| `MM_USER_NATIVE_HEAP_BASE` | `0x0000008500000000` | 4 GiB | anonymous memory (the `vm_map` call)    |
| `MM_USER_NATIVE_DMA_BASE`  | `0x0000008600000000` | 4 GiB | driver-owned DMA regions (`dma_region_alloc`) |

`mm_user_region_place(context, window, pages, frames, owned, ...)` records a
region backed by a contiguous frame run at the lowest gap of a window, with one
unmapped page between it and the next region; its pages arrive through
`mm_handle_page_fault`. `mm_user_region_reserve(context, window, pages, ...)`
records an anonymous region (`MEM_REGION_FLAG_ANON`) the same way with no
backing at all: the call allocates no frame, so its cost does not depend on the
size. A page of such a region gets a zeroed frame of its own at first touch —
a fault, or an `mm_user_access` that reaches it, a read included — and the
page table is the only record of the touch; a touch that finds no free frame
is refused. Removal and teardown free the frame of every present 4 KiB leaf in
the region's range, so nothing but that first-touch path maps into an
anonymous region. The zeroing is ordered before the translation that
exposes the frame (aarch64: `dmb ishst` before the leaf store), so no CPU reads
the frame's previous contents through it.
`mm_user_region_remove(context, base, size)` removes a
whole region: it unmaps the pages on every CPU while holding the context's
region lock (one invalidation per range, `paging_unmap_range_in_root`), drops
the record, and frees the frames when the region owns them. For an anonymous
region it walks the page tables over the region's range
(`paging_collect_4k_in_root`), descending only into present tables, so the
cost follows the tables present in the range — those of the touched pages and
any empty ones an earlier region left there, since no unmap frees a table —
and not the reservation. Each walk call holds the page-table lock for at most
`PAGING_COLLECT_STEP_BUDGET` steps and may return no page before the range
ends; the free loop runs until its cursor reaches the end. One
`paging_unmap_pages_in_root` (one cross-CPU invalidation) covers 32 touched
pages, each batch is invalidated before its frames are freed, and no frame is
freed under the page-table lock. Context teardown frees them the same way,
without the unmap.
A frame the kernel holds through `mm_user_access` at that moment stays
allocated until that access ends. The calls that use them are in
[11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md#native-system-calls).

#### `mem_region_t`

```c
typedef struct {
    uint64_t base;          // virtual start address
    uint64_t phys_base;     // physical backing start (0: not demand-mappable)
    uint64_t size;          // bytes
    uint64_t backing_pages; // frames the context owns behind phys_base
    uint32_t flags;         // MEM_REGION_FLAG_*
    mem_region_type_t type;
} mem_region_t;
```

`mem_region_type_t` is `MEM_REGION_WASM_LINEAR` (0), `MEM_REGION_IPC`,
`MEM_REGION_DEVICE`, `MEM_REGION_STACK`, `MEM_REGION_HEAP`, `MEM_REGION_CODE`.
The flags are `MEM_REGION_FLAG_READ` (bit 0), `WRITE` (1), `EXEC` (2), `USER` (3),
`DEVICE` (4), and `PHYS_EXTERNAL` (31), which marks frames the context must not
free.

#### Demand Mapping and Page Fault Handling

`mm_handle_page_fault(context_id, addr, access, out_mapped_base)`:

`access` is an `MM_FAULT_*` mask (`memory.h`): present, write, user, exec. The
architecture's exception handler decodes it from its fault syndrome (x86_64: the
`#PF` error code, in `x86_pf_access`); nothing above the arch layer sees the raw
syndrome. The handler calls `mm_handle_page_fault` on the faulting CPU.

1. Rejects `MM_FAULT_PRESENT` faults (protection violation, not absence).
2. Takes the context's `regions_lock`, held through step 5, and finds the
   containing `mem_region_t` for `addr`.
3. Checks the user/write/exec bits against region flags, and refuses a region
   whose `phys_base` is 0.
4. Computes `phys_page = region->phys_base + (page_base − region->base)`.
5. Calls `paging_map_4k_in_root(ctx->root_table, page_base, phys_page, flags)`.

This is a demand-mapping model: physical pages are allocated at region
creation (`mm_context_alloc_region`) but not mapped into the page table
until a fault fires. The fault handler wires the specific page on demand.

---

### Shared Memory

`memory.c` has no cross-process sharing. Processes share memory through transfer
buffers (`src/kernel/xfer_buffer/xfer_buffer.c`): an object owned by one context,
with borrows that grant other contexts read or write rights. Its frames come from
`pfa_alloc_pages`. The owner holds one reference on each until it releases the
object or exits. Each CPU window mapped over them pins them
(`xfer_buffer_cpu_pin`) until it is unmapped or revoked. Each borrow-side DMA
mapping holds one reference on every page its range touches, taken at
`xfer_buffer_dma_map_borrow` and dropped only when its mapper unmaps it or the
mapper's reap finds its device quiesced -- not when the borrow is revoked or the
owner lets go -- so a device is never left transferring into a freed frame; a
mapping whose mapper died unquiesced keeps its reference for good. Each copy
between an object and kernel or guest memory (`xfer_buffer_read` /
`xfer_buffer_write`, through `xfer_buffer_copy_out` / `xfer_buffer_copy_in`)
holds one reference on every page its range touches, taken with the authority
check and dropped when the copy ends, so a release or an owner exit during the
copy frees those frames only then. The object,
borrow, window and DMA model is in [12-dma-transfers.md](12-dma-transfers.md);
where a window lands in a WASM process is the next section.

---

### Pinned VA Arena (buffer overlays, rings, and any stable mapping)

**Linear memory above a WASM process's formal size is where pinned mappings
go**: every mapping that must keep a stable virtual address for its lifetime
lands there. Consumers include all transfer-buffer overlays (compositor framebuffer
and backbuffer, font-service font data, GFX window surfaces), the per-socket
network ring buffers
([Networking → Socket Data Plane](22-networking-virtio-net-and-stack.md)),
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
> grow/relocation path. In a link set the library instances' views alias those
> PTEs: each alias follows the main module's PTE to its frame and its access,
> so a read-only window is read-only in every view
> ([Dynamic Libraries](41-dynamic-libraries.md), "WARP: One Instance per
> Module"). Nothing `memory.grow` handed to the guest is ever a
> window: the guest's allocator gets memory only from `memory.grow`, which
> returns pages above the formal size at that moment
> (`src/libc/src/stdlib.c`), so every page the guest ever received lies below
> the formal size as it stood before any window placed above it.
>
> Every alias page holds its own reference on the frame it maps
> (`linmem_slot_alias_set` takes it, `linmem_slot_alias_put` drops it): a frame
> the main slot gave up stays allocated, and is not handed out again, until the
> last alias of it is re-pointed or released, so a stale alias can never reach
> reused memory.
>
> The **window arena** is the linear memory a placement extended the formal
> size over (`linmem_window_arena.h`, recorded per process). No `memory.grow`
> ever returns it, so a window unmapped there leaves a gap only windows use.
> A window **revoked** under its holder (a lender's release or unborrow, a
> lender's exit; [DMA Transfers](12-dma-transfers.md), "CPU windows") leaves
> no gap: its range stays reserved and reads zeros until the holder unmaps it
> or exits, so no later window lands where the holder may still look. A
> placement takes the lowest free spot in the arena before it extends
> the formal size again. A window remapped as it resizes (a libui surface: the
> new one is mapped before the old one is unmapped) therefore alternates
> between two spots instead of climbing the reservation until a map fails
> (#418). WARP places this way in `warp_linmem_place_phys`
> (`src/kernel/warp/link.cpp`); `tests/test_xfer_map_churn.py` pins it for bare
> maps and `tests/test_window_resize_churn.py` for a resizing libui window.

Three failure modes this rules out, each a consequence of a mapping that changes
underneath a holder while the physical pages it referenced stay live elsewhere:

1. **Relocation.** If the runtime grows linear memory by realloc-and-copy, the
   physical pages behind a given offset change and any holder of the old pages
   is silently stale. Fixed by a **non-relocating, demand-committed** backing
   (reserve VA up front, commit pages in place). For WARP this is the
   reserve-and-commit model over a 2 GiB VA slot (`WARP_LINMEM_VA_STRIDE`)
   ([WARP Ring3 → §15](31-warp-ring3-implementation.md#15--linear-memory-reserve-and-commit-no-relocation)).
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

#### WASM Atomics

In a WASM guest that ordering comes only from **atomic** accesses to the ring
indices. Guests are compiled with WebAssembly atomics (`-matomics` for C,
`-mcpu generic+atomics` for Zig), and WARP executes the threads
proposal's `atomic.fence`, every `i32`/`i64` atomic load and store (8, 16, 32
and 64 bit), and every read-modify-write form: `atomic.rmw.add`/`.sub`/`.and`/
`.or`/`.xor`/`.xchg` and `atomic.rmw.cmpxchg`, each in its `i32`, `i64` and
narrow `_u` widths. `memory.atomic.notify` and `memory.atomic.wait` are not
decoded; a module containing one fails to compile when it is spawned. Every
atomic is sequentially consistent, and an access whose address is not aligned
to its width traps (`UNALIGNED_ATOMIC`) before it touches memory; an access past
the committed linear memory is bounds-checked like a plain one. A
read-modify-write returns the value memory held before it, zero-extended from
a narrow width; `cmpxchg` compares that value with `expected` truncated to the
width and stores `replacement` truncated to the width only on a match.

The machine code behind each (`libs/warp`, sanctioned in
`libs/SANCTIONED_PATCHES.md`):

| Access | x86_64 | aarch64 (baseline, ARMv8.0) | aarch64 with LSE (ARMv8.1) |
|---|---|---|---|
| load | `mov` | `ldr`; `dmb ish` | as baseline |
| store | `mov`; `mfence` | `dmb ish`; `str`; `dmb ish` | as baseline |
| `add`, `sub` | `lock xadd` (the operand negated for `sub`) | `ldaxr`/`stlxr` loop; `dmb ish` | `ldaddal` (the operand negated for `sub`); `dmb ish` |
| `xchg` | `xchg` (implicitly locked) | `ldaxr`/`stlxr` loop; `dmb ish` | `swpal`; `dmb ish` |
| `and`, `or`, `xor` | `lock cmpxchg` loop | `ldaxr`/`stlxr` loop; `dmb ish` | `ldclral` (of the complemented operand), `ldsetal`, `ldeoral`; `dmb ish` |
| `cmpxchg` | `lock cmpxchg` | `ldaxr`; compare; `stlxr` loop, `clrex` on a mismatch; `dmb ish` | `casal`; `dmb ish` |

The narrow widths use the `b` and `h` forms of the same instructions; a narrow
`casal` compares only the low 8 or 16 bits, so `expected` is truncated like the
loop's comparison.

A locked x86 instruction is a full barrier. On aarch64 the acquire-exclusive
load and release-exclusive store order the read-modify-write against the
acquire and release accesses around it, but a later plain `ldr` of an atomic
load may still be satisfied before the `stlxr` is visible; the trailing
`dmb ish` closes that window, so a read-modify-write followed by an atomic load
of another location is ordered as the memory model requires. An LSE
instruction with acquire and release semantics (`AL`) is ordered the same way
and keeps the same trailing `dmb ish`.

**Choosing the form on aarch64.** FEAT_LSE is optional before ARMv8.1: Apple
M-series and Neoverse cores have it, the Raspberry Pi 4's Cortex-A72 does not.
The kernel reads `ID_AA64ISAR0_EL1.Atomic` (bits [23:20], `0b0010` or above is
LSE; Arm ARM D17.2.61) on every CPU as it comes up and keeps the features all
of them share (`cpu_isa_features`, `cpu_features.h`), so on a big.LITTLE mix a
thread may migrate to any core. The first use freezes the set and logs it
(`[cpu] ISA features of every CPU: lse|none`). That use is the first module
compile, which runs once the scheduler does, after `smp_cpus_up` has brought
every secondary up, so normally every CPU has joined by then. A CPU that comes
up after the freeze without a frozen feature is parked rather than brought
online, since code for the set may already exist; the boot CPU reports it and
starts the next one ([aarch64 Platform](38-aarch64-platform.md), "SMP"). The Kconfig switch `WASMOS_WARP_ARM64_LSE`
(default `y`) permits LSE; like Linux's `CONFIG_ARM64_LSE_ATOMICS` it never
forces it. Off, the loops are used on every CPU, which reproduces an ARMv8.0
core's code on LSE hardware. WARP compiles each module for the features both
allow (`wasm_driver_cpu_features`, logged once as `[warp-driver] atomics: LSE`
or `... LDAXR/STLXR loops (<reason>)`) and records in its binary the features
the code it emitted requires.

An AOT binary compiled ahead of time may need features a given system lacks;
its package record names them, and the kernel compiles the module at load
instead of running it (doc 13, "AOT Binaries"). AOT targets the baseline by
default, so packaged code runs on every aarch64 core.

A fence orders nothing on its own: the wasm memory model orders fences only
against atomics, and the Binaryen pass clang runs after every guest link
deletes them. So a publisher release-stores the index and a consumer
acquire-loads it (`wasmos/vring.h`, `wasmos/ringbuf.h`), and a flag word two
sides update concurrently is updated with a read-modify-write
(`wasmos_ringbuf_set_flags`).

---

### Kernel Access to User Memory

Kernel code never dereferences a user virtual address. Every root maps all RAM
at `KERNEL_PHYSMAP_BASE` (§Address Space Layout), so the kernel reaches a user
page through the frame behind it. There is no root switch, no bounce buffer and
no dedicated stack, and the access does not depend on which address space the
CPU runs on: any context can be named, for example to write a reply into
another process's buffer. Physical memory is mapped, not copied.

`mm_user_access(context_id, user_addr, size, needed_flags, fn, arg)`
(`memory.h`, `memory.c`) is the one validated path from a user range to kernel
pointers. It calls `fn(arg, piece, offset, len)` once per page of the range, in
ascending order; `piece` is the physmap pointer to that page's bytes. User
pages are not physically contiguous, so a piece never crosses a page.

#### Access Protocol

1. Arguments: a context other than 0, a non-zero address and size, a range that
   does not wrap, `needed_flags` of `MEM_REGION_FLAG_READ` and/or `WRITE`.
2. The whole range is checked against the context's regions under
   `regions_lock`: every page lies in a region carrying `USER`, `READ` and the
   needed flags. A range refused here reaches no callback.
3. Per page, under `regions_lock`:
   - `paging_pin_user_page_in_root` walks the context's page tables and takes
     one reference on the frame (`pfa_try_pin_page`) under the page-table lock, so
     the walk and the pin are one step with respect to every map and unmap. The
     leaf entry itself must grant the access to user mode: a page mapped
     read-only inside a writable region, such as a read-only transfer-buffer
     window in linear memory, is refused for a write. The frame must take the
     reference (§Frames the Accessor Does Not Reach).
   - A page with no translation is demand-mapped from its region's backing
     (`mm_ensure_user_range_mapped_locked`; pages already mapped stay as they
     are) and pinned.
4. `fn` runs on the physmap pointer with no mm lock held, then the reference is
   dropped (`pfa_free_pages`). One frame is held at a time.

**Frames are held for the access.** An owner unmaps a page before it frees the
frame, so a frame pinned under the page-table lock is live, and a thread of the
process that unmaps and frees the page while `fn` runs leaves the frame
allocated until `fn` returns. The kernel therefore never touches a freed frame,
which poison-on-free (§Frame Poisoning and Violations) would report as a write
after free (`tests/unit/test_mm_user_access.c`).

**Copies.** `mm_user_read` and `mm_user_write` are copies over the accessor,
for fixed-size values. The kernel buffer may be a physmap pointer into the very
frame the user range resolves to (a transfer buffer its owner also has mapped),
so each page is copied as by `memmove`. A request descriptor the kernel validates and then acts
on is read into a kernel struct first: other threads of the process can rewrite
user memory at any moment, and the snapshot keeps the value checked and the
value used the same. That is the only reason for the copy.

**Results.** 0, or a packed code (`abi/errors.yaml`, domain `kernel`) that may
cross a subsystem boundary unchanged: `BAD_POINTER` for a refused argument,
context or range, or a leaf entry that denies the access;
`USER_PAGE_UNAVAILABLE` for a permitted page with no frame to hold (a region
without backing, a page unmapped during the access, a frame the accessor does
not reach). A callback's
own non-zero value stops the walk and is returned. A failure after the first
page leaves the earlier pages visited.

#### Frames the Accessor Does Not Reach

The kernel touches a frame only while it holds a reference on it. A page whose
frame cannot take one (`pfa_try_pin_page`) is refused with
`USER_PAGE_UNAVAILABLE`, although the process itself reads and writes the page
freely:

- **Frames the frame allocator does not track or never handed out: device
  memory and firmware RAM.** In a guest these are the linear-memory windows
  made by `wasmos_framebuffer_map`, by `wasmos_xfer_buffer_map` of a
  `BUFFER_KIND_FRAMEBUFFER` buffer, and by `wasmos_phys_map` (firmware ACPI
  tables). Device memory is in no physmap
  at all, so there is no kernel pointer to hand out for it.
- **A frame already holding the maximum of 254 references, and a quarantined
  frame.**

The refusal is an error to the caller. It is never a frame violation
(§Frame Poisoning and Violations): the frame is named by a guest pointer, not
by a kernel owner that could have got its accounting wrong.

WARP host calls reach guest memory through the kernel alias of the linear-memory
slot, bounds-checked by `warp_mem`, not through this accessor
([31-warp-ring3-implementation.md](31-warp-ring3-implementation.md) §13.4). Its
callers are the process manager's spawn path, the user mutex and the ring-3
probe loaders.

`mm_user_range_permitted(context_id, addr, size, needed_flags)` is a pure
permission check (no mapping; 0 means permitted) used by syscall entry paths that need to
validate a user pointer before acting on it.

`mm_context_map_physical(context_id, virt, phys, size, flags)` maps a
physical device memory range (e.g., GOP framebuffer) into a context's
`MEM_REGION_WASM_LINEAR` window. Validates alignment (4KB), size, and that
the virtual range fits within the existing linear region.

---

### WASM Linear Memory: Unified Ownership (implemented)

A linear memory described in more than one place lets the same offset resolve
to different physical pages: a backing that grows by reallocate-and-copy (see
[WARP Ring3 → §15](31-warp-ring3-implementation.md#15--linear-memory-reserve-and-commit-no-relocation))
leaves every earlier view of it stale.

**Implemented model.** Each module has a single **non-relocating** backing that
every view references:

- Reserve a 2 GiB linear-memory VA slot up front; demand-commit pages
  in place; never relocate (WARP's reserve-and-commit model).
- The module's memory and `MEM_REGION_WASM_LINEAR` describe the **same
  physical pages** for the module's lifetime, so the user-memory accessor
  (`mm_user_access`), the kernel alias and the guest see the same bytes.
- Pinned windows (above) are placed above the formal size, or in a gap an
  earlier window left there; heap and data commit from the bottom.

---

### Slab Allocator

`src/kernel/slab.c` provides a minimal fixed-size slab for small kernel
objects. It is optional infrastructure alongside the main static-table
allocation patterns.

**Three size classes, with their static first chunks:**

| Class | Object size | Slots | BSS usage |
|-------|-------------|-------|-----------|
| 0     | 32 B        | 128   | 4 KB      |
| 1     | 64 B        | 128   | 8 KB      |
| 2     | 128 B       | 96    | 12 KB     |

Total BSS: ~24 KB.

Each allocation prepends a 4-byte `slab_header_t` (magic `0x51AB` + class
index). `kalloc_small(size)` selects the smallest class where
`size + sizeof(slab_header_t) ≤ chunk_size`. A class whose free list is empty grows
by one 4 KiB frame (`slab_class_grow`), which is never returned to the frame
allocator. It returns null if no frame is left or no class fits (`size` above
124).

`kfree_small(ptr)` validates the magic and class index before pushing the
chunk back to its free list. Invalid magic or out-of-range class index is
silently dropped. The slab is guarded by `g_slab_lock`, so `kalloc_small` /
`kfree_small` are SMP-safe and process-independent.

#### kmem: kernel container allocator

`src/kernel/kmem.c` is the allocator for generic kernel container metadata —
the nodes of `hashmap.c` and of the shared `list` and `idtable` containers
(`src/shared`, through their `container_alloc` hook; e.g. the xfer-buffer
registry's object and borrow lists). `kmem_alloc` tries three sources in order:

1. the global slab (`kalloc_small` / `kfree_small`);
2. whole pages from `pfa_alloc_pages`, headed by a
   `kmem_page_header_t { uint32_t magic, pages; uint64_t phys, self; }` that
   `kmem_free` uses to return them;
3. a fixed 256 KiB arena, only before those two are ready. Arena memory is never
   reclaimed.

kmem does not call the kernel `malloc`/`free` (`warp/linker_stubs.cpp`): they
forward to `kalloc_small` alone and fail above its largest class. The slab, page,
and arena sources are process-independent, so a kernel-global container node
outlives the process that was running when it was allocated.

---

### Known Constraints

**The frame allocator's tables are allocated below the bootstrap window
(#1360).** The free-extent table (about 8 B per page) and the refcount and
poison tables (about 1.1 B per page) come from below
`KERNEL_BOOTSTRAP_WINDOW_BYTES`, first fit from the bottom of RAM. x86_64
panics `range_table_failed` from 25 GiB of RAM (the window is 64 MiB). On
aarch64 they use up the RAM below 2 GiB that driver DMA regions need from about
450 GiB, and no longer fit below 4 GiB near 1.3 TiB.

**RAM above `KERNEL_PHYSMAP_BYTES` is not mapped (#1359).** The allocator still
hands out such a frame, and `phys_to_virt` of it lands in slot 511 (on aarch64
the kernel image's window).

**No intent-based allocation API exists yet.** All callers embed the
physical-address ceiling directly. Adding or changing the constraint requires
finding all call sites.

**`mm_context_create` always allocates three fixed regions.** A WASM process
that never uses its stack or heap base still consumes physical pages for them
at context creation time. Region size is not currently configurable from
WASMOS-APP metadata.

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

- **Region sizing at context create**: whether WASMOS-APP metadata should
  control initial region pages rather than the fixed defaults (16/2/4).
- **Resident vs. committed**: `process_stats_t` reports committed memory --
  linear-memory pages the runtime committed (`wasm_runtime_mem_usage`), kernel
  stacks, and the runtime's per-pid allocations plus the package image and a native
  driver's committed heap -- never reserved VA, so the 2 GiB reserve-and-commit
  linear-memory slot
  ([WARP Ring3 → §15.4](31-warp-ring3-implementation.md#154--accounting-impact-ps))
  does not inflate it. Every committed page is backed, so committed equals
  resident until something is paged out. Page-table frames are not counted.
