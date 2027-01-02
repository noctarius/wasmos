## Memory Management

This document covers the WASMOS kernel memory subsystem in full implementation
detail: the physical frame allocator, the kernel address space, the address
spaces of WASM (WARP) and native ring-3 processes, sharing, kernel access to
user memory and the kernel allocators. The authoritative sources are
`src/kernel/physmem.c`, `src/kernel/arch/<arch>/paging.c`, `src/kernel/memory.c`,
`src/kernel/slab.c`, `src/kernel/kmem.c`, `src/kernel/native_driver.c`,
`src/kernel/linmem_slots.c`, `src/kernel/include/warp_ring3.h`,
`src/kernel/include/arch/<arch>/vm_layout.h`, and their headers.

Open work in this area is tracked as issues, listed under
[Known Constraints](#known-constraints).

---

---

### Physical Memory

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
`pfa_alloc_pages_above` middle split therefore always has a slot. Finding the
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
start is converted to physical. Unconverted, the reservation overlaps nothing.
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
bootstrap window, so no run is dropped however many the map holds. A table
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
  three are allocated below it. A window that cannot hold them halts boot
  rather than faulting. `paging_init`'s root maps only the kernel image there,
  so right after the switch, before the next allocation,
  `pfa_tables_to_physmap` re-points the tables (and the poison bitmap beside
  the refcount array) at their physmap addresses. On aarch64 the physmap
  covers the RAM below the window from the switch on and the rest only once
  `paging_init` has extended it (§Kernel Address Space, Bootstrap and the Physmap Build), so the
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
The caller must check before use. No fallback or retry is performed.

#### Frame Poisoning and Violations

Poisoning is always on, with no build switch. `mm_init` enables it with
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

### Kernel Address Space

`src/kernel/include/paging.h` is the architecture-neutral page-table interface:
mapping flags are `MEM_REGION_FLAG_*`, never raw page-table bits, and a root
table is an opaque value. `src/kernel/arch/x86_64/paging.c` implements it with
x86_64 4-level page tables and CR3 switching. `src/kernel/arch/aarch64/paging.c`
implements the same interface with the same slot geometry: a process's root is
a TTBR0 table, the kernel half lives in one TTBR1 table shared by every address
space and never switched, memory types come from `MAIR_EL1` (Device-nGnRE,
Normal write-back) rather than PAT/PCD bits, updates follow break-before-make
with broadcast TLB invalidation, and every root carries an ASID, so a root
switch keeps the other roots' translations
([38-aarch64-platform.md](38-aarch64-platform.md)). A root is an opaque value,
not an address: the frame on x86_64, the TTBR0 value (frame plus ASID) on
aarch64. `paging_root_frame` names its frame. A mapping removed or changed while
another CPU may hold it is dropped everywhere with
`paging_invalidate_range_all` ([28-smp.md](28-smp.md), MM/TLB Safety Contract).
`paging_sync_instruction_cache()` is the hook code loaders call after writing
instructions. It is a no-op on x86_64 and cleans the data cache and invalidates
the instruction cache on aarch64. The kernel virtual layout constants
(`KERNEL_HIGHER_HALF_BASE`, the MMIO and WARP linmem windows) live in
`include/arch/<arch>/vm_layout.h`, selected through `include/arch/vm_layout.h`.

#### Address Space Layout

Each top-level slot covers 512 GiB. The user slot and the kernel slots are
disjoint, and every root carries the kernel slots.

**x86_64** (PML4):

| PML4 slot | Range | Contents | Access |
|-----------|-------|----------|--------|
| 0 | `0x0` to `0x7F_FFFF_FFFF` | Kernel root: the `entry.S` identity map of physical [0, 4 GiB) (`KERNEL_BOOT_IDENTITY_BYTES`). Context root: a private deep copy, stripped before ring 3. Other roots: empty | supervisor |
| 1 | `0x80_0000_0000` to `0xFF_FFFF_FFFF` | User slot, private to each root, 4 KiB leaves only ([Process Address Spaces](#process-address-spaces)) | user, W^X |
| 2-255 | | unused | |
| 256-509 | `0xFFFF_8000_0000_0000` to `0xFFFF_FEFF_FFFF_FFFF` | Linear-memory window: 65024 slots of 2 GiB (`WARP_LINMEM_VA_STRIDE`) | supervisor |
| 510 | `0xFFFF_FF00_0000_0000` to `0xFFFF_FF7F_FFFF_FFFF` | Physmap of all RAM (`KERNEL_PHYSMAP_BYTES`, 512 GiB), read/write, never executable | supervisor |
| 511 | `0xFFFF_FF80_0000_0000` to top | PDPT 509 (`0xFFFF_FFFF_4000_0000`): kernel MMIO slot. PDPT 510 (`KERNEL_HIGHER_HALF_BASE`, `0xFFFF_FFFF_8000_0000`): kernel image, by section | supervisor, W^X |

**aarch64** (TTBR0 per process, TTBR1 shared, 4 levels, 4 KiB granule,
T0SZ = T1SZ = 16):

| Table and slot | Range | Contents |
|----------------|-------|----------|
| TTBR0 slot 0 | `0x0` to `0x7F_FFFF_FFFF` | Kernel root: low identity map of physical [0, 4 GiB) (`entry.S`). Context root: a private copy, stripped at ring-3 entry. Fresh roots: empty |
| TTBR0 slot 1 | `0x80_0000_0000` to `0xFF_FFFF_FFFF` | User slot, 4 KiB pages only |
| TTBR1 L0 256-509 | `0xFFFF_8000_0000_0000` to `0xFFFF_FEFF_FFFF_FFFF` | Linear-memory window, as on x86_64 |
| TTBR1 L0 510 | `0xFFFF_FF00_0000_0000` to `0xFFFF_FF7F_FFFF_FFFF` | Physmap, Normal write-back, read/write, never executable, 4 KiB pages only |
| TTBR1 L0 511 | `0xFFFF_FF80_0000_0000` to top, 1 GiB per L1 entry | L1[0]: kernel image at `KERNEL_HIGHER_HALF_BASE` (`0xFFFF_FF80_0000_0000`), by section, the image lying below physical 64 GiB. L1[64..127]: EFI runtime span (`KERNEL_EFI_RUNTIME_VA`, `0xFFFF_FF90_0000_0000`, 64 GiB). L1[128..255]: platform-device span (`KERNEL_DEVICE_MAP_VA`, `0xFFFF_FFA0_0000_0000`, 128 GiB, Device-nGnRE). L1[256]: framebuffer aperture (`KERNEL_MMIO_FB_VA`, `0xFFFF_FFC0_0000_0000`) and the driver device-window span. L1[257]: ECAM (`KERNEL_ECAM_VA`) |

Both arches keep the linear-memory window and the physmap at the same indices.
The slots of the kernel half are copied by value into every root, so an
address in them means the same thing whichever root is live.

#### Physmap

`KERNEL_PHYSMAP_BASE = 0xFFFFFF0000000000` maps every RAM frame
the UEFI memory map reports (system-memory types, including ACPI reclaim and
NVS, `pfa_for_each_physmap_range`) at `KERNEL_PHYSMAP_BASE + phys`, read/write
and never executable, under every root. `paging_init` builds it: 2 MiB pages
with 4 KiB edges on x86_64, whose page-directory-pointer table every user root
copies by value, and 4 KiB pages on aarch64, so a stack-guard unmap never splits
a block. `physmap.h` is the interface: `phys_to_virt`, `virt_to_phys`,
`virt_is_physmap`, `kernel_virt_to_phys`, and `KERNEL_SHARED_VA_MIN`, the
lowest address valid under every root from the start (the stack checks use
it). A frame from the frame allocator is reached through `phys_to_virt`
whatever its address: no allocation carries a ceiling for kernel reach. The
remaining limits are ceilings for device reach (driver DMA regions below 2 GiB
through `dma_region_reserve`, `BLOCK_BUFFER_PHYS_LIMIT` at 2 GiB) and two floors:
linear memory from `WASMOS_BUFFER_PHYS_LIMIT` (64 MiB) up, and WARP JIT code from
`WARP_JIT_PHYS_MIN` (256 MiB) up. Transfer-buffer backing has neither. Device
memory is not in the physmap. The physmap is read/write and never executable:
WARP writes JIT code through it, and the code runs only in ring 3, through the
user mapping.

#### Bootstrap and the Physmap Build

Before `paging_init`, `entry.S` identity-maps
physical [0, 4 GiB) (`KERNEL_BOOT_IDENTITY_BYTES`) and maps a bootstrap window of
physical [0, `KERNEL_BOOTSTRAP_WINDOW_BYTES`) at `KERNEL_HIGHER_HALF_BASE`
(64 MiB on x86_64, 4 GiB on aarch64, whose first GiB,
`KERNEL_BOOTSTRAP_DEVICE_BYTES`, is Device-nGnRE for the early console). The
loader places the boot_info run below 4 GiB (`EFI_ALLOCATE_MAX_ADDRESS`). Page
tables made before the root switch come from below the boot mapping. After
it, they come from RAM the physmap maps below `KERNEL_PHYSMAP_BYTES`. The
bootstrap window ends with the root switch. The console UART is mapped in the
new tables before the switch and handed its new VA as the first step after it
(`map_boot_console`). The frame allocator's tables, which `pfa_init` placed
below the window, move to the physmap next (`pfa_tables_to_physmap`).

At 2 MiB of tables per GiB of RAM, the aarch64 physmap takes its tables from
the RAM it maps. It covers only the RAM below the bootstrap window at the switch,
with tables from there, and extends over the rest right after the switch, through
itself. A table's frame comes from the part of its run already mapped when that
part has a free frame, and from below the bootstrap window otherwise: a run's
first tables, and any table whose mapped span has none (runtime, ACPI and
persistent-memory runs are not on the free list). A frame that cannot be
allocated after the switch panics (`physmap_extend_failed`). The extension runs
still in `paging_init` on the boot CPU, before anything else allocates and before
any other CPU starts, and its leaves only go from invalid to valid, so no TLB
maintenance is needed. Until it ends, the kernel reaches no RAM above the window:
the memory map is read through the identity map, and the boot_info shadow is
built after `mm_init`.

#### Kernel Image

`KERNEL_HIGHER_HALF_BASE` is the kernel's link base: the image
is linked at the base plus its physical load address, and `paging_init` maps
exactly the image there and nothing else, as 4 KiB pages by section
(`linker.ld`):

| Range                                              | Sections                               | Access                     |
|----------------------------------------------------|----------------------------------------|----------------------------|
| `__kernel_start` to `__kernel_rodata_start`         | `.text`                                | read-only, executable      |
| `__kernel_rodata_start` to `__kernel_data_start`    | `.rodata`, `.eh_frame`, except tables, `.init_array` | read-only, never executable |
| `__kernel_data_start` to `__kernel_end`             | `.data`, `.bss`, boot stack            | read/write, never executable |

None of it is user-accessible. On aarch64 `.text` is executable at EL1 only.
Any VA at the base other than the image's pages is unmapped, so
`KERNEL_HIGHER_HALF_BASE + phys` is not an alias of a frame: kernel code
reaches frames through the physmap, devices through their own spans (the
device spans below), and firmware memory through `firmware_map`
(`firmware_table.h`). `firmware_map` returns the physmap address of firmware
memory and maps any page the physmap lacks there on first use (the firmware may
type an ACPI table as reserved, which the physmap does not map), read-only and
never executable. `firmware_table_map` sizes the mapping from an ACPI table's
header and refuses a length over `FIRMWARE_TABLE_MAX_BYTES` (16 MiB) with only
the header mapped, so a corrupt header cannot pull gigabytes of physical space
into the physmap. `tests/test_kernel_wx.py` checks the image's permissions at
run time: a store to `.text` and a fetch from an allocated frame's physmap or
`KERNEL_HIGHER_HALF_BASE + phys` alias all fault (boot option
`debug.protection_test`).

#### Device Spans and Device Windows

On x86_64, PDPT slot 509 of the shared higher half (`KERNEL_MMIO_PDPT_INDEX`,
1 GiB at `0xFFFFFFFF40000000`) holds supervisor-only device mappings. Because
the higher-half PDPT is one shared page, a mapping installed there appears under
every CR3. Its lower half carries the GOP framebuffer (`KERNEL_MMIO_FB_VA`). The
last 2 MiB hold the kernel's fixed device pages: the LAPIC
(`KERNEL_MMIO_LAPIC_VA`, `0xFFFFFFFF7FE00000`), the IOAPIC
(`KERNEL_MMIO_IOAPIC_VA`) and the MMIO scratch page (`KERNEL_MMIO_SCRATCH_VA`).
Between them (`KERNEL_MMIO_DEVICE_VA`, 510 MiB) lie the memory-mapped register
windows drivers are granted (doc 10, Register Windows), mapped by
`device_window_map` (`src/kernel/device_window.c`). On aarch64 the same
jobs are done by the spans of TTBR1 slot 511 (table above): the boot console and
platform devices through `kernel_device_map`, the framebuffer, ECAM and driver
device windows from `KERNEL_MMIO_FB_VA`, and the EFI runtime span, whose data is
never executable while runtime code stays writable and executable until the EFI
Memory Attributes Table is read (doc 04, #1326).

- A window is page-aligned, at most `DEVICE_WINDOW_MAX_BYTES` (2 MiB), outside
  system RAM (`pfa_range_overlaps_ram`) and mapped uncached.
- A window is reference-counted: each memory-mapped region of a driver's spawn
  profile holds one reference, and a range inside a live window shares it. The
  capability record owns the references and drops them when the driver is
  reaped (`capability_release_context`). The last release unmaps the window
  and invalidates it on every CPU (`paging_invalidate_range_all`) before its
  table entry and VA span are reused.
- At most `DEVICE_WINDOW_LIMIT` (64) windows are live at once. A new one takes
  the lowest free span.

No device memory is ever mapped directly into a native process. Register
windows reach a native driver through the `io_region_read`/`io_region_write`
system calls over the kernel's `device_window` mapping (doc 10).

#### Linear-Memory Window

PML4 entries 256-509 (`WARP_LINMEM_TOP_INDEX`, `WARP_LINMEM_TOP_COUNT`) are the
kernel-side home of WASM linear memory: one 2 GiB slot per WARP process,
supervisor-only (`linmem_slots.h`). The window is the range `[256, 510)` of
the top-level table. The kernel root owns the page-directory-pointer tables,
made as slots are first used. A user root copies one when a page-table walk or a
kernel page fault meets it missing (`paging_sync_linmem_window`). On aarch64
the same entries of the shared TTBR1 table hold the window. `paging_map_4k_in_root`
refuses a user mapping outside the user slot, so ring 3 never reaches a slot. The
slot layout and the ring-3 view of the same frames are in
[Kernel Alias and Linear-Memory Slot](#kernel-alias-and-linear-memory-slot).

#### Kernel Stacks

Each thread's kernel stack is a `[guard][stack][guard]` run from
`pfa_alloc_pages` (`PROCESS_STACK_SIZE`, 512 KiB per process), used at its
physmap address, which is mapped under every root, so a stack stays reachable
whatever root is live. The guard pages are cut out of the physmap with
`paging_unmap_4k`, so an overrun is a deterministic page fault. Canaries catch
corruption that does not reach a guard. The guards are mapped again before the
frames are freed, since a freed frame is reused through the physmap.

#### W^X and Page-Table Flags

`mm_region_flags_valid` rejects any region with `USER | WRITE | EXEC`
simultaneously. This is checked at `mm_context_add_region_slot` time, and
`paging_map_4k_in_root` refuses the combination too, so no writable-executable
user mapping can be registered or installed.

The physmap is never executable, WARP JIT allocations included. The kernel
image is mapped by section: only `.text` is executable, and it is read-only.
`.rodata` is read-only, and `.data`, `.bss` and the boot stack are never
executable (Address Space Layout above). On x86_64 CR0.WP makes the read-only
pages read-only to the kernel too.

Callers pass `MEM_REGION_FLAG_*`, never page-table bits. `MEM_REGION_FLAG_DEVICE`
selects device memory: PCD|PWT on x86_64, which is UC under the power-on PAT
(the kernel does not reprogram the PAT), and Device-nGnRE on aarch64. The LAPIC,
IOAPIC and MMIO scratch pages and the driver device windows use it. The x86_64
bits:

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

---

### Process Address Spaces

Two kinds of process run in ring 3 and their address spaces differ: a WASM
process, whose guest code WARP compiles and runs in ring 3 over a linear memory,
and a native ring-3 process, whose ELF image the kernel loads. Both use the user
slot only. The sections below give the common rules first, then one complete map
for each kind.

#### Roots and Slot Policy

A process has up to three distinct page-table roots:

| Root | Created by | Holds in the user slot | Runs on it |
|------|------------|------------------------|------------|
| Kernel root | `paging_init` | nothing. The low slot is the bootstrap identity map, kept | kernel threads before and outside a process |
| Context root (`mm_context_t.root_table`) | `mm_context_create`, through `paging_create_address_space`, for every process | the regions recorded in the context, demand-mapped. The low slot is a private deep copy, stripped at ring-3 entry | a native ring-3 process (its only user root), and a WASM process's kernel thread in ring 0 |
| WARP ring-3 root (`wasm_driver.r3_user_root`) | `warp_r3_setup`, through `paging_create_address_space` | everything in the [WASM map](#address-space-map) | WARP guest code (`paging_switch_root`, restored on return) |

A WARP guest never runs on the context root ([11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md),
"A WARP Guest Runs Against the Active Root, Not the Context Root"). The
context's region list describes only the context root. The WARP ring-3 root is
built with `paging_map_4k_in_root` directly and registers no regions, so
`mm_user_access`, `mm_handle_page_fault` and `mm_user_range_permitted` never see
a WARP guest's code, linear memory, stack or windows. Host calls reach guest
memory through the kernel alias of the linear-memory slot (`warp_mem`), not
through the regions.

`paging_create_address_space(out_root)` allocates a new top-level table from any
frame (`pfa_alloc_pages`) and copies the kernel ranges by value from the kernel
root: on x86_64 PML4[511] (the kernel image and MMIO slot), PML4[510] (the
physmap) and the linear-memory window entries (256-509) the kernel root has so
far. On aarch64 the kernel half is the shared TTBR1 table, and the new TTBR0
table is empty. The user slot starts empty, and so does the low slot, since
`IDENTITY_PD_COUNT` is 0.

`paging_clone_low_slot_in_root(root)` gives the new root a private deep copy of
the kernel root's low slot (the bootstrap identity map): fresh page-directory
and page-table frames, with 2 MiB leaf entries copied verbatim. It touches no
other slot. Process spawn calls it, because an early kernel-mode process runs
through that map.

`paging_strip_low_slot_in_root(root)` removes the low slot before a process
enters ring 3 (`process_set_user_entry`, `process_enter_user`). This is part of
the ring-3 hardening path. The low-slot copy is the root's own at every table
level, so stripping it, or destroying a root that still has it, frees every table
frame beneath it as well as the slot's top table. Only a table frame identical to
the kernel root's at the same index is skipped, as shared. Leaf frames are never
freed there: in the low slot they are the kernel's identity map.

`paging_verify_user_root(root, log)` / `paging_verify_user_root_no_low_slot`
enforce the allowed top-level slots. Only the low slot (pre-strip), the user
slot, the physmap slot (identical to the kernel root's), the kernel image and MMIO
slot, and the linear-memory window's entries, each absent or identical to the
kernel root's, are permitted. Inside the kernel image slot the image's
page-directory may be present only over the entries that cover the image. Any
other populated slot is a verification failure.

The user slot is the single user range `[USER_VA_MIN, USER_VA_MAX)` =
`[0x80_0000_0000, 0x100_0000_0000)` (`USER_PML4_INDEX = 1` on x86_64). It takes
4 KiB leaves only, and `paging_map_4k_in_root` refuses a user mapping outside it.
The user-fault classifier accepts only that range. A user mapping starts no
lower than `USER_VA_MIN`, so user VA 0 is not mappable: the low slot is the
bootstrap identity map in the kernel root and is stripped from every process
root before ring 3, and a linear memory at user VA 0 would remove no address
translation anyway, since WARP addresses linear memory as a base register plus
the guest offset and keeps the per-instance basedata at negative offsets below
that base.

#### Memory Contexts

`src/kernel/memory.c` wraps the PFA and paging layers into per-process memory
contexts. A context records the user regions of the context root.

##### `mm_context_t`

```c
typedef struct {
    uint32_t id;              // context identity (== pid at creation)
    uint64_t root_table;      // physical address of the top-level table
    uint32_t region_count;
    list_t   regions;         // list of mem_region_t
    ksync_spinlock_t regions_lock; // serialises regions and region_count
} mm_context_t;
```

`regions_lock` guards every walk and change of a context's regions. A thread
of the process can fault on one CPU while another adds or removes a region on
another, so the fault path holds the lock from the region lookup through the
mapping: a fault never maps a page computed from a region another thread has
removed, nor a backing it has freed (`tests/unit/test_mm_regions.c`). Readers
outside `memory.c` take copies (`mm_context_region_for_type`,
`mm_context_region_at`). Paging, the slab, and the frame allocator take their
own locks beneath it ([LOCK_HIERARCHY.md](../LOCK_HIERARCHY.md)).

The global context list (`g_contexts`) grows in chunks of 16. The root
context (`g_root_ctx`, id 0) is static and not in the dynamic list.
`MM_MAX_CONTEXTS = 128` is a guard constant the list does not enforce.

##### Context Lifecycle

`mm_context_create(id)` allocates a fresh address space and records no region in
it (#1362). Regions arrive as the process's loader and system calls place them
(below). After creation, `paging_verify_user_root` is called. Creation fails and
all resources are released if verification fails. The root context (id 0) has no
user regions and is refused by `mm_user_access`.

`mm_context_destroy(id)` frees the backing pages of every region not marked
`MEM_REGION_FLAG_PHYS_EXTERNAL`, destroys the address space, and removes the
context from the list.

##### `mem_region_t` and Region Placement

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
The type is a tag: it does not choose an address. The flags are
`MEM_REGION_FLAG_READ` (bit 0), `WRITE` (1), `EXEC` (2), `USER` (3), `DEVICE` (4),
`ANON` (30), which marks an anonymous region with no backing of its own, and
`PHYS_EXTERNAL` (31), which marks frames the context must not free.

Four calls place regions in the user slot. Each records the region under
`regions_lock` and maps nothing until a page is touched, unless stated.

- `mm_user_region_place(context, window, pages, frames, owned, ...)` records a
  region backed by a contiguous frame run at the lowest gap of a window, with one
  unmapped guard page after it before the next region. The first region of a
  window starts at the window base with no leading guard. Its pages arrive through
  `mm_handle_page_fault`.
- `mm_user_region_place_at(context, base, pages, frames, flags, type)` records a
  region at an exact address with no guard and owns its frames. Native image
  segments use it.
- `mm_user_region_reserve(context, window, window_size, pages, ...)` records an
  anonymous region (`MEM_REGION_FLAG_ANON`) the same way with no backing at all:
  the call allocates no frame, so its cost does not depend on the size. A page
  of such a region gets a zeroed frame of its own at first touch (a fault, or an
  `mm_user_access` that reaches it, a read included), and the page table is the
  only record of the touch. A touch that finds no free frame is refused. Removal
  and teardown free the frame of every present 4 KiB leaf in the region's range,
  so nothing but that first-touch path maps into an anonymous region. The zeroing
  is ordered before the translation that exposes the frame (aarch64: `dmb ishst`
  before the leaf store), so no CPU reads the frame's previous contents through
  it.
- `mm_user_region_remove(context, base, size)` removes a whole region: it unmaps
  the pages on every CPU while holding the context's region lock (one
  invalidation per range, `paging_unmap_range_in_root`), drops the record, and
  frees the frames when the region owns them. For an anonymous region it walks
  the page tables over the region's range (`paging_collect_4k_in_root`),
  descending only into present tables, so the cost follows the tables present in
  the range (those of the touched pages and any empty ones an earlier region left
  there, since no unmap frees a table) and not the reservation. Each walk call
  holds the page-table lock for at most `PAGING_COLLECT_STEP_BUDGET` steps and may
  return no page before the range ends, and the free loop runs until its cursor
  reaches the end. One `paging_unmap_pages_in_root` (one cross-CPU invalidation)
  covers 32 touched pages, each batch is invalidated before its frames are freed,
  and no frame is freed under the page-table lock. Context teardown frees them the
  same way, without the unmap. A frame the kernel holds through `mm_user_access`
  at that moment stays allocated until that access ends.

A fault in no region is fatal to the faulting thread. The unmapped guard page
between regions of a window therefore turns an overrun into that fault. The
calls that use these functions are in
[11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md#native-system-calls).

##### Demand Mapping and Page Fault Handling

`mm_handle_page_fault(context_id, addr, access, out_mapped_base)`:

`access` is an `MM_FAULT_*` mask (`memory.h`): present, write, user, exec. The
architecture's exception handler decodes it from its fault syndrome (x86_64: the
`#PF` error code, in `x86_pf_access`), and nothing above the arch layer sees the
raw syndrome. The handler calls `mm_handle_page_fault` on the faulting CPU. It
serves context roots: a WARP guest's root records no regions.

1. Rejects `MM_FAULT_PRESENT` faults (protection violation, not absence).
2. Takes the context's `regions_lock`, held through step 5, and finds the
   containing `mem_region_t` for `addr`.
3. Checks the user/write/exec bits against region flags, and refuses a region
   whose `phys_base` is 0.
4. Computes `phys_page = region->phys_base + (page_base − region->base)`.
5. Calls `paging_map_4k_in_root(ctx->root_table, page_base, phys_page, flags)`.

This is a demand-mapping model: a region's frames exist when the region is
recorded, and a page is wired into the page table when a fault fires on it. An
anonymous region takes its own path at first touch (above).

#### WASM Process (WARP)

A WASM process's guest code runs in ring 3 on the WARP ring-3 root (Roots and
Slot Policy above). The root holds the guest's compiled code, its linear memory,
the trampolines and the native stack, at the fixed addresses of
`src/kernel/include/warp_ring3.h`. The constants are the same on x86_64 and
aarch64. There is no IPC, device, heap or kernel-data region in this root.
[31-warp-ring3-implementation.md](31-warp-ring3-implementation.md) §3.1 gives the
same map with the rationale of each row.

##### Address Space Map

Offsets are from `USER_VA_MIN` (`0x80_0000_0000`). Every mapping is made by the
kernel before any guest code runs unless the last column says otherwise.

| Start | Size | What | Access | Mapped by | When |
|-------|------|------|--------|-----------|------|
| `0x80_0000_0000` (`WARP_R3_JIT_BASE`) | nominally up to 512 MiB (not enforced for the main module, #1364) | JIT or AOT code of the main module (member 0). Its frames lie at or above `WARP_JIT_PHYS_MIN` (256 MiB), and the kernel alias through the physmap is read/write, never executable | R-X | `warp_mem_ring3_map_jit_at` | after compile or AOT load |
| `0xA0_0000_0000` minus basedata | basedata length, whole pages | WARP basedata: per-instance fields at negative offsets from the linear-memory base (memory size, fences, trap state, stack bound) | RW- | `warp_mem_ring3_map_linmem_at` | at instantiation, then republished incrementally as the page count grows, on every host call (`warp_ring3_sync_linmem_user_window`) |
| `0xA0_0000_0000` (`WARP_R3_LINMEM_BASE`) | up to 2 GiB minus 4 KiB minus basedata | guest linear memory: the same frames as the kernel slot alias. Pages commit on demand and never relocate. A read-only window is published read-only | RW- (per page, the kernel alias's access) | same function | same |
| `0xA0_8000_0000` (`WARP_R3_HC_TRAMPOLINE`) | 4 KiB | host-call stubs: `WARP_HC_MAX` (256) stubs of 8 B (x86_64) or 16 B (aarch64) | R-X | `warp_r3_setup` | at setup, before JIT and linear memory |
| `0xA0_8000_1000` (`WARP_R3_RET_TRAMPOLINE`) | 4 KiB | return stub, the memory-helper stub at +0x10, the entry stub at +0x20 | R-X | `warp_r3_setup` | same |
| `0xA0_8000_2000` (`WARP_R3_STACK_BASE`) | 256 KiB (`WARP_R3_STACK_SIZE`), up to `WARP_R3_STACK_TOP` `0xA0_8004_2000` | the ring-3 native stack, one per address space. The call frame (arguments, trap code, result, entry target and SP, member proxies at +128) sits at its bottom, and the stack grows down toward it. Frames at or above 256 MiB | RW- | `warp_r3_setup` | same |
| `0xA1_0000_0000` (`WARP_R3_FIBER_BASE`) | 32 libraries x 32 MiB (`WARP_R3_FIBER_STRIDE`) | fiber stacks of the native-backed libraries of a link set: per library up to 16 fibers (`WASMOS_NLIB_MAX_FIBERS`) of up to 1 MiB (`WASMOS_NLIB_MAX_FIBER_STACK`), each preceded by one never-mapped page. Present only for link sets with native-backed libraries | RW- | `warp_link_native_map` | at link-set load |
| `0xB0_0000_0000` (`WARP_R3_STUBS_BASE`) to `WARP_R3_STUBS_LIMIT` (`0xB8_0000_0000`) | up to 32 GiB (128 B per stub) | cross-instance call stubs and `wasmos:native` import stubs of a link set | R-X | link-set loader | at link-set load |
| `0xB8_0000_0000` (`WARP_R3_TABLE_BASE`) to `WARP_R3_TABLE_LIMIT` (`0xC0_0000_0000`) | up to 32 GiB | the link set's funcref table (a u32 count at ENTRIES-8, entry 0 at +32, 32 B per entry) | R-- | link-set loader | at link-set load and `dlopen` |
| `0xC0_0000_0000` (`WARP_R3_MEMBER_BASE`) + (k−1) x 8 GiB, k = 1..32 (`WARP_R3_MEMBER_MAX`) | 8 GiB each, ending at the top of the user slot | library k of the link set. +0: its JIT code (up to 2 GiB). +2 GiB (`WARP_R3_MEMBER_NATIVE_OFFSET`): the native payload image of a native-backed library (up to `WASMOS_NLIB_MAX_IMAGE`, 1 GiB, with segment permissions). +4 GiB (`WARP_R3_MEMBER_LINMEM_OFFSET`): its linear-memory window (basedata below it), whose PTEs alias the main module's frames | R-X, per segment, RW- | `warp_mem_ring3_map_jit_at`, `warp_mem_ring3_map_linmem_at`, `native_lib_map` | link-set load, `dlopen` |

The two trampoline pages and the stack sit at the 2 GiB boundary above the
linear-memory base (`WARP_R3_HC_TRAMPOLINE = WARP_R3_LINMEM_BASE + 0x80000000`),
so linear memory owns `[base − basedata, base + 2 GiB)` and the next mapping
above it is the trampolines. A process with no library has only the first six
rows. It becomes a link set whenever it carries `dylink.0` or names a library
([41-dynamic-libraries.md](41-dynamic-libraries.md), "Loading at Spawn"), which
includes everything linked against `libc.wlp`.

##### Kernel Alias and Linear-Memory Slot

Linear memory lives in a kernel slot of the window: `linmem_slot_va(i) =
WARP_LINMEM_VA_BASE + i * WARP_LINMEM_VA_STRIDE`. Page 0 of a slot holds the
`AllocHeader` at its end (kernel only, never published to ring 3), basedata
follows from +4 KiB in whole pages, and linear memory comes after it, so the base
is page-aligned and the capacity is the stride minus 4 KiB minus basedata. Frames
come one at a time from `pfa_alloc_pages_above(WASMOS_BUFFER_PHYS_LIMIT)`,
zeroed, and are mapped supervisor read/write. The ring-3 view
(`WARP_R3_LINMEM_BASE`) maps the same frames, so the kernel alias and the guest
see the same bytes, and a frame the guest has not touched is committed only when
the block grows over it.

A block that has not yet grown is a contiguous physmap allocation published at
the same user base. The reserve hint (`warp_linmem_reserve_hint_for`, floor
512 MiB) moves it into a slot at the first page-backed grow. Some boot modules
never leave the contiguous layout, and that is a normal state. The pool holds
65024 slots (`linmem_slot_count`, bitmap chunks of 64 made on demand, lowered by
the `linmem.slots=N` boot option).

In a link set each library instance has a member slot whose linear-memory pages
alias the main slot's frames (`linmem_slot_alias`), each alias page holding its
own reference. The aliases are re-pointed on every main-slot frame change
(`warp_linmem_members_follow`). The contract is in
[41-dynamic-libraries.md](41-dynamic-libraries.md), "WARP: One Instance per
Module".

WARP host calls reach guest memory through the kernel alias, bounds-checked by
`warp_mem`, not through `mm_user_access`
([31-warp-ring3-implementation.md](31-warp-ring3-implementation.md) §13.4).

**Accounting.** `process_stats_t` reports committed memory: linear-memory pages
the runtime committed (`wasm_runtime_mem_usage`), kernel stacks, and the
runtime's per-pid allocations plus the package image and a native driver's
committed heap. It never counts reserved VA, so the 2 GiB reserve-and-commit
slot ([WARP Ring3 → §15.4](31-warp-ring3-implementation.md#154--accounting-impact-ps))
does not inflate it. Every committed page is backed, so committed equals
resident until something is paged out. Page-table frames are not counted.
Resident accounting is tracked in #184.

##### Layout Inside Linear Memory

Linear memory starts at offset 0 of the guest's address space, with the
per-instance basedata below it. The loader places every module of a link set in
the one linear memory
([41-dynamic-libraries.md](41-dynamic-libraries.md), "Memory Layout"):

- A position-independent main module (C and C++ linked `-pie`) is, low to high,
  a null guard, its shadow stack, its data and bss at `__memory_base`, then the
  data of each library in load order, each followed by that library's shadow
  stack, and last the heap from `__heap_base` (owned by the allocator). The main
  stack is placed first so an overflow runs into the null guard.
- A fixed-layout main module (Zig, Rust, TinyGo, AssemblyScript, and C without
  `-pie`) has its data, stack and `__heap_base` fixed at link time. A library
  region below its data holds the libraries and their stacks. A stack-first
  language (Zig, Rust, TinyGo) puts its stack at `[0, stack size)`, so an
  overflow leaves the linear memory and fails the bounds check.
- A library's shadow stack follows its data, and the outermost call into a library
  has no bound of its own (#1361).
- The guest's allocator takes pages only from `memory.grow`, which returns the
  pages above the formal size at that moment. The manifest `heap_size` is the
  initial linear-memory size hint.
- Each coroutine activation has its own shadow-stack region in linear memory
  (`warp/activation.h`). The kernel does not drive the switcher yet, so a process
  has one fixed ring-3 stack ([32-coroutines-futures-promises.md](32-coroutines-futures-promises.md),
  §52.8, #1156).

Pinned windows are placed above the formal size, or in a gap an earlier window
left there. Heap and data commit from the bottom.


##### Pinned VA Arena (buffer overlays, rings, and any stable mapping)

**Linear memory above a WASM process's formal size is where pinned mappings
go**: every mapping that must keep a stable virtual address for its lifetime
lands there. Consumers include all transfer-buffer overlays (compositor framebuffer
and backbuffer, font-service font data, GFX window surfaces), the per-socket
network ring buffers
([Networking → Socket Data Plane](22-networking-virtio-net-and-stack.md)),
and any future pinned mapping. The common requirement is that **both endpoints
reference the same physical pages for the whole lifetime of the mapping**: a
one-shot copy tolerates a mapping that moves between calls, a persistent shared
mapping does not. This invariant makes that safe:

> Any pinned mapping exposed to a WASM process is placed in memory the guest's
> own allocator can never be handed: **above the process's formal linear-memory
> size** (what `memory.size` reports), after which the mapper extends the
> formal size over it, or in a free part of the process's **window arena**. It
> is backed by dedicated physical pages, with PTEs **established once and owned
> solely by the transfer-buffer mapper**, never touched by the linear-memory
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
> A window **revoked** under its holder (a lender's release or unborrow, or a
> lender's exit, see [DMA Transfers](12-dma-transfers.md), "CPU windows") leaves
> no gap: its range stays reserved and reads zeros until the holder unmaps it
> or exits, so no later window lands where the holder may still look. A
> placement takes the lowest free spot in the arena before it extends
> the formal size again. A window remapped as it resizes (a libui surface: the
> new one is mapped before the old one is unmapped) therefore alternates
> between two spots instead of climbing the reservation until a map fails
> (#418). WARP places this way in `warp_linmem_place_phys`
> (`src/kernel/warp/link.cpp`). `tests/test_xfer_map_churn.py` pins it for bare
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
   (an overlay aliasing linear memory). Avoided by disjoint VA *and* PA
   ranges, trivially affordable in the 48-bit user VA space.
3. **Multi-alias desync.** The same page mapped twice, with one alias repointed
   while the other is still used. Avoided by giving the shared window a **single
   PTE owner** (the overlay mapper), never co-managed with the grow path.

The one genuine constraint, not self-inflicted, is that a WASM process can
only dereference addresses inside its own linear memory, so the shared window
must live *within* that offset space. The invariant is one-sided: a **native**
peer (e.g. `net-stack`) has a normal address space and maps the same physical
pages at any stable VA, so all mapping volatility is on the WASM side.

Correct memory ordering (release/acquire on the ring indices) is a *separate*
requirement layered on top: it governs visibility ordering of accesses to a
correctly mapped page and does nothing if the page itself moved.

#### Native Ring-3 Process

A native ring-3 process is a `.wap` image tagged `WASMOS_NATIVE_SYSCALL_ABI_TAG`
(font-service, gfx-compositor, net-stack, the GPU drivers, the test probe, see
[11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md),
"Which Workloads Reach Ring 3"). It runs on its context root after
`process_enter_user` strips the low slot, and every region it owns is recorded in
the context. The windows are the same on both architectures
(`src/kernel/include/memory.h`), each placed with the calls of
[`mem_region_t` and Region Placement](#mem_region_t-and-region-placement).

| Start | Size | What | Access | Mapped by | When |
|-------|------|------|--------|-----------|------|
| `0x84_0000_0000` (`ND_DEVICE_VIRT_BASE`) + n x 16 MiB (`ND_MAP_STRIDE`), n < 64 (`ND_BORROW_PER_OWNER_MAX`) | 16 MiB per mapping, a 1 GiB span | transfer-buffer windows: the owner's `xfer_buffer_acquire` (the framebuffer object included) and `xfer_buffer_map_borrowed`. Recorded as a `MEM_REGION_DEVICE` region with no backing of its own, READ plus WRITE when the borrow allows | R or RW | `nd_window_map`: `mm_context_add_region` and `paging_map_4k_in_root` for every page | eagerly at acquire or map. Unmapped at release or revoke (a revoked writable window points at a reserve frame set, a read-only one at the shared zero page) |
| `0x85_0000_0000` (`MM_USER_NATIVE_HEAP_BASE`) | 4 GiB window | anonymous memory of the `vm_map` call (`MEM_REGION_HEAP` tag), and where a process puts the thread stacks it creates. `THREAD_CREATE` takes the user stack top from the caller and does not validate it against mappings | RW- NX | `mm_user_region_reserve`, from `sys_native_vm_map`. `vm_unmap` is restricted to this window | at system-call time. No per-process limit (#784) |
| `0x86_0000_0000` (`MM_USER_NATIVE_DMA_BASE`) | 4 GiB window | driver-owned DMA regions (`dma_region_alloc`): contiguous zeroed frames below 2 GiB that the region owns, Normal write-back (DMA is coherent on every supported platform). Tagged `MEM_REGION_DEVICE` and mapped without the DEVICE flag | RW- NX | `mm_user_region_place` after `dma_region_reserve` | at system-call time, pages on first touch |
| `0x87_0000_0000` (`MM_USER_NATIVE_STACK_BASE`) | 4 GiB window, its first page never given out | the main-thread stack: one anonymous region of `stack_bytes` (16 pages when 0) reserved from the window base plus 4 KiB, so the page below the stack is unmapped and a downward overflow faults, with a guard page above. Its top is the `stack_top` handed to `process_enter_user` | RW- NX | `mm_user_region_reserve` | at load, a zeroed frame per first-touched page |
| `0x88_0000_0000` (`MM_USER_IMAGE_BASE`) | 4 GiB window | the ELF `PT_LOAD` segments at their link address. The image is linked at this base (`native(ring3=True)`) and refused if it lies outside the window (`native_image_check_ring3`). Each run is a `MEM_REGION_CODE` region owning zeroed frames, with the RELRO write dropped | per `p_flags`, W^X | `nd_r3_load_piece`, through `mm_user_region_place_at` (no guard between segments) | recorded at start, pages on first touch |

Gaps between regions of a window keep one unmapped trailing guard page, and a
fault in no region is fatal to the thread, which is how an overflow of the main
thread's stack is contained. The startup record (arguments, spawn information)
is read through a client-owned transfer buffer (`native_spawn_info_view`), not
placed on the stack. A thread a process creates runs on the stack top the caller
names.

---

### Sharing

`memory.c` has no cross-process sharing. Processes share memory through transfer
buffers (`src/kernel/xfer_buffer/xfer_buffer.c`): an object owned by one context,
with borrows that grant other contexts read or write rights. Its frames come from
`pfa_alloc_pages`, with no ceiling. The owner holds one reference on each until it
releases the object or exits. Each CPU window mapped over them pins them
(`xfer_buffer_cpu_pin`) until it is unmapped or revoked. Each borrow-side DMA
mapping holds one reference on every page its range touches, taken at
`xfer_buffer_dma_map_borrow` and dropped only when its mapper unmaps it or the
mapper's reap finds its device quiesced, not when the borrow is revoked or the
owner lets go, so a device is never left transferring into a freed frame. A
mapping whose mapper died unquiesced keeps its reference for good. Each copy
between an object and kernel or guest memory (`xfer_buffer_read` /
`xfer_buffer_write`, through `xfer_buffer_copy_out` / `xfer_buffer_copy_in`)
holds one reference on every page its range touches, taken with the authority
check and dropped when the copy ends, so a release or an owner exit during the
copy frees those frames only then. The object, borrow, window and DMA model is in
[12-dma-transfers.md](12-dma-transfers.md).

Where a window lands depends on the kind of process:

| Window | WASM process | Native process |
|--------|--------------|----------------|
| Transfer-buffer CPU window, framebuffer object | the window arena, above the formal linear-memory size (`warp_xfer_window_map`, `warp_framebuffer_map`) | a 16 MiB slot of the `0x84_0000_0000` span |
| Driver DMA region | the window arena (`warp_region_alloc`), frames from `dma_region_reserve` below 2 GiB | the DMA window at `0x86_0000_0000` |

A WASM process additionally maps block buffers (`warp_block_buffer_map`) and
firmware tables (`wasmos_phys_map`) into the arena. The arena rules are the
[Pinned VA Arena](#pinned-va-arena-buffer-overlays-rings-and-any-stable-mapping)
invariant. A native peer (for example `net-stack`) maps the same physical pages at
any stable VA.

---

### Kernel Access to User Memory

Kernel code never dereferences a user virtual address. Every root maps all RAM
at `KERNEL_PHYSMAP_BASE` (Kernel Address Space above), so the kernel reaches a
user page through the frame behind it. There is no root switch, no bounce buffer
and no dedicated stack, and the access does not depend on which address space
the CPU runs on: any context can be named, for example to write a reply into
another process's buffer. Physical memory is mapped, not copied.

`mm_user_access(context_id, user_addr, size, needed_flags, fn, arg)`
(`memory.h`, `memory.c`) is the one validated path from a user range to kernel
pointers. It calls `fn(arg, piece, offset, len)` once per page of the range, in
ascending order, and `piece` is the physmap pointer to that page's bytes. User
pages are not physically contiguous, so a piece never crosses a page. It covers
the regions of a context root: native processes, the process manager's spawn
path (a path read from a caller's context), the user mutex and the ring-3 probe
loaders call it. WARP host calls do not (see above).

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
     window, is refused for a write. The frame must take the reference
     (§Frames the Accessor Does Not Reach).
   - A page with no translation is demand-mapped from its region's backing
     (`mm_ensure_user_range_mapped_locked`, pages already mapped stay as they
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
so each page is copied as by `memmove`. A request descriptor the kernel validates
and then acts on is read into a kernel struct first: other threads of the process
can rewrite user memory at any moment, and the snapshot keeps the value checked
and the value used the same. That is the only reason for the copy.

**Results.** 0, or a packed code (`abi/errors.yaml`, domain `kernel`) that may
cross a subsystem boundary unchanged: `BAD_POINTER` for a refused argument,
context or range, or a leaf entry that denies the access.
`USER_PAGE_UNAVAILABLE` is for a permitted page with no frame to hold (a region
without backing, a page unmapped during the access, a frame the accessor does
not reach). A callback's own non-zero value stops the walk and is returned. A
failure after the first page leaves the earlier pages visited.

#### Frames the Accessor Does Not Reach

The kernel touches a frame only while it holds a reference on it. A page whose
frame cannot take one (`pfa_try_pin_page`) is refused with
`USER_PAGE_UNAVAILABLE`, although the process itself reads and writes the page
freely:

- **Frames the frame allocator does not track or never handed out: device
  memory and firmware RAM.** In a native process this is the framebuffer
  object's window in the `0x84_0000_0000` span
  ([11-ring3-isolation-and-separation.md](11-ring3-isolation-and-separation.md#native-system-calls)).
  Device memory is in no physmap at all, so there is no kernel pointer to hand
  out for it.
- **A frame already holding the maximum of 254 references, and a quarantined
  frame.**

The refusal is an error to the caller. It is never a frame violation
(§Frame Poisoning and Violations): the frame is named by a user pointer, not by a
kernel owner that could have got its accounting wrong.

`mm_user_range_permitted(context_id, addr, size, needed_flags)` is a pure
permission check (no mapping, 0 means permitted) used by syscall entry paths that
need to validate a user pointer before acting on it.

---

### Kernel Allocators

#### Slab Allocator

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

`src/kernel/kmem.c` is the allocator for generic kernel container metadata,
the nodes of `hashmap.c` and of the shared `list` and `idtable` containers
(`src/shared`, through their `container_alloc` hook, for example the xfer-buffer
registry's object and borrow lists). `kmem_alloc` tries three sources in order:

1. the global slab (`kalloc_small` / `kfree_small`);
2. whole pages from `pfa_alloc_pages`, headed by a
   `kmem_page_header_t { uint32_t magic, pages; uint64_t phys, self; }` that
   `kmem_free` uses to return them;
3. a fixed 256 KiB arena, used before the frame allocator and slab can serve and
   when `pfa_alloc_pages` finds no frame. Arena memory is never reclaimed.

kmem does not call the kernel `malloc`/`free` (`warp/linker_stubs.cpp`): they
forward to `kalloc_small` alone and fail above its largest class. The slab, page,
and arena sources are process-independent, so a kernel-global container node
outlives the process that was running when it was allocated.

---

### WASM Atomics

In a WASM guest that ordering comes only from **atomic** accesses to the ring
indices. Guests are compiled with WebAssembly atomics (`-matomics` for C,
`-mcpu generic+atomics` for Zig), and WARP executes the threads
proposal's `atomic.fence`, every `i32`/`i64` atomic load and store (8, 16, 32
and 64 bit), and every read-modify-write form: `atomic.rmw.add`/`.sub`/`.and`/
`.or`/`.xor`/`.xchg` and `atomic.rmw.cmpxchg`, each in its `i32`, `i64` and
narrow `_u` widths. `memory.atomic.notify` and `memory.atomic.wait` are not
decoded, so a module containing one fails to compile when it is spawned. Every
atomic is sequentially consistent, and an access whose address is not aligned
to its width traps (`UNALIGNED_ATOMIC`) before it touches memory, and an access past
the committed linear memory is bounds-checked like a plain one. A
read-modify-write returns the value memory held before it, zero-extended from
a narrow width. `cmpxchg` compares that value with `expected` truncated to the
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

The narrow widths use the `b` and `h` forms of the same instructions. A narrow
`casal` compares only the low 8 or 16 bits, so `expected` is truncated like the
loop's comparison.

A locked x86 instruction is a full barrier. On aarch64 the acquire-exclusive
load and release-exclusive store order the read-modify-write against the
acquire and release accesses around it, but a later plain `ldr` of an atomic
load may still be satisfied before the `stlxr` is visible, so the trailing
`dmb ish` closes that window, so a read-modify-write followed by an atomic load
of another location is ordered as the memory model requires. An LSE
instruction with acquire and release semantics (`AL`) is ordered the same way
and keeps the same trailing `dmb ish`.

**Choosing the form on aarch64.** FEAT_LSE is optional before ARMv8.1: Apple
M-series and Neoverse cores have it, the Raspberry Pi 4's Cortex-A72 does not.
The kernel reads `ID_AA64ISAR0_EL1.Atomic` (bits [23:20], `0b0010` or above is
LSE, Arm ARM D17.2.61) on every CPU as it comes up and keeps the features all
of them share (`cpu_isa_features`, `cpu_features.h`), so on a big.LITTLE mix a
thread may migrate to any core. The first use freezes the set and logs it
(`[cpu] ISA features of every CPU: lse|none`). That use is the first module
compile, which runs once the scheduler does, after `smp_cpus_up` has brought
every secondary up, so normally every CPU has joined by then. A CPU that comes
up after the freeze without a frozen feature is parked rather than brought
online, since code for the set may already exist. The boot CPU reports it and
starts the next one ([aarch64 Platform](38-aarch64-platform.md), "SMP"). The Kconfig switch `WASMOS_WARP_ARM64_LSE`
(default `y`) permits LSE. Like Linux's `CONFIG_ARM64_LSE_ATOMICS` it never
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

### Known Constraints

- **RAM above `KERNEL_PHYSMAP_BYTES` is not mapped (#1359).** The allocator hands
  out such a frame, and `phys_to_virt` of it lands in slot 511 (on aarch64 the
  kernel image's window).
- **The frame allocator's tables are allocated below the bootstrap window
  (#1360).** x86_64 panics `range_table_failed` from 25 GiB of RAM (the window
  is 64 MiB). On aarch64 they use up the RAM below 2 GiB that driver DMA regions
  need from about 450 GiB.
- **Shadow stacks of link-set libraries are not bounded (#1361).** A library's
  stack follows its data, and the outermost call into a library has no bound.
- **The legacy fixed regions are still created until #1362.** A context still gets
  the LINEAR placeholder, STACK and HEAP regions at creation, context 0 still
  gets its boot regions, and the IPC and DEVICE bases remain. The maps above are authoritative.
- **No intent-based allocation API exists (#1363).** Callers embed the
  physical-address ceiling directly.
- **The main module's JIT window bound is not enforced (#1364).** The 512 MiB
  bound of `WARP_R3_JIT_BASE` is a convention for the main module.
- **Resident-memory accounting (#184).** `process_stats_t` reports committed
  memory only.
