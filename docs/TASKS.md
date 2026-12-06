# Active Tasks

This file is the agent-facing work index: it lists unfinished, actionable work
by subsystem. It is not a changelog and does not repeat completed baseline
work. See `STATUS.md` for the current implementation snapshot, `git log` for
history, and `ARCHITECTURE.md` for the complete document map.

## How to Use This File

- Work is moving to GitHub issues (labels: type via the issue type, plus
  `P0`-`P3`, `area:*`, `arch:*`, `runtime:*`). An item that reads
  `Moved to #N` lives in that issue; read and update it there, not here.
  Every open work item has moved; the two `[P2]` entries left in place are
  standing rules, not work. File new work as an issue, not here.
- Treat each top-level section as an independent workstream. Read its linked
  architecture document before changing the subsystem.
- Keep tasks concrete and remove them when their done condition is met; record
  the resulting baseline in `STATUS.md`.
- Preserve ABI parity across wasm3, WARP, native, libc, and libsys variants.
- QEMU integration targets share `build/esp`; run them sequentially.
- Code citations (`file:line`) point at a live `TODO`/`FIXME` marker or the
  exact site of the gap; verify the line before acting (code moves).
- Every item carries exactly one category tag. The tag states what kind of
  change the item is, not how urgent it is:
  - `[BUG]` — the code does something incorrect: a wrong result, a crash, a
    leak, a race, a memory-safety violation, or a documented contract the
    implementation does not honour. A `[BUG]` is safe to fix on its own.
  - `[FEATURE]` — a capability that does not exist yet.
  - `[ENHANCEMENT]` — existing behaviour is correct but should be better:
    scaling limits, hardening against inputs not yet reachable, performance,
    or ergonomics.
  - `[CLEANUP]` — removal or consolidation with no behaviour change: dead
    code, duplicated definitions, superseded shims.
  - `[TEST]` — missing coverage, or coverage that does not exercise what it
    claims to.
  - `[DOCS]` — a documentation or IDL-doc statement that disagrees with the
    code. Fixing one changes no behaviour, but a wrong contract in a header or
    in `abi/*.yaml` propagates to every caller written against it.
- Every item also carries a priority tag. Priority is about consequence and
  blocking, not effort:
  - `[P0]` — something is broken right now on a default path: a gate that is
    red, a feature that cannot work at all, or a defect reachable by an
    unprivileged guest. Fix before starting anything new in that subsystem.
  - `[P1]` — memory-unsafe, a silently-unenforced security check, data loss, or
    a limitation that blocks a direction the project has already committed to.
  - `[P2]` — should be fixed; nothing is blocked on it.
  - `[P3]` — opportunistic. Do it while already in the file.
- A `[P0]`/`[P1]` `[BUG]` in a subsystem is a reason not to build on that
  subsystem yet; that is the whole point of carrying both tags.

- Prefer draining `[BUG]` before `[FEATURE]` in a subsystem you are about to
  extend: several entries here describe defects that a new caller would
  otherwise inherit.

## Kernel, Memory, and Isolation

Source: `architecture/06-memory-management.md`,
`architecture/10-capability-and-policy.md`,
`architecture/11-ring3-isolation-and-separation.md`, and
`architecture/28-smp.md`.

- [x] [BUG][P1] WARP's `wasmos_phys_map` (`warp_phys_map`,
  `src/kernel/warp/link.cpp`) never checked the `mmio.map` capability, so any
  WARP guest importing `wasmos.phys_map` could copy arbitrary physical memory
  into its linear memory; with `mmio.map`, both runtimes handed out system RAM.
  Fixed by making `phys_map` a mapping instead of a copy on both runtimes:
  `phys_map(phys_lo, phys_hi, size)` maps firmware ACPI table memory into the
  pinned arena and returns the offset of the byte at `phys`; it refuses a
  caller without `mmio.map` (`kernel.NOT_AUTHORIZED`) and any byte outside the
  firmware's ACPI extents (`kernel.PHYS_NOT_FIRMWARE`,
  `pfa_range_is_firmware_table`). The windows are recorded per process
  (`src/kernel/phys_map.c`) and, under WARP, unmapped from the linear-memory
  slot at reap before its decommit would free the firmware frames.
  `tests/test_phys_map.py`, `test_phys_map`, `test_physmem`.
- [x] [BUG][P1] A WARP overlay window shared pages with the guest's heap.
  `warp_linmem_place_phys` placed a window above WARP's lazy commit frontier,
  which lies inside the module's formal memory, and libc's `malloc` bumped its
  cursor through any window committed above the heap. Doom's zone heap and its
  window surface shared pages, and the engine trapped one frame in. Windows now
  go above the formal size, which the mapper extends over them before its
  commit probe (so the probe can no longer throw past the module's size), and
  `malloc` starts from `__heap_end` and resumes above whatever `memory.grow`
  reports was committed past its limit. Regression:
  2026-11-30-heap-grows-through-overlay (`tests/test_xfer_map_alias.py`).
- [ ] [BUG][P2] Moved to #169: WARP `framebuffer_map` frames reach `pfa_free_pages` at reap; the slot frames it replaced leak
- [ ] [GAP][P3] Moved to #307: `phys_map` windows are writable
- [ ] [BUG][P2] Moved to #170: An x86_64 guest with more than about 512 MiB of RAM panics at boot
- [x] [BUG][P1] Authenticate device-inventory publishers. Device-manager checks
  every record on `devmgr.inv` against its sender: `inventory.device` for PCI
  and ACPI records and scan completion (pci-bus, acpi-bus), `inventory.storage`
  for block and volume records (ata, virtio-blk, partition manager, volume
  manager). A refused publication is dropped and logged, a refused retirement
  answered with `WASMOS_ERR_DEVMGR_NOT_PUBLISHER`
  (`tests/test_devmgr_inventory_auth.py`). The capabilities are only as strong
  as the rule over which images may declare them -- see the signed-package
  entry below.
- [x] [ENHANCEMENT][P2] Cross-CPU TLB invalidation. DONE.
  `paging_invalidate_range_all(va, len)` returns once no CPU can use a
  translation of the range: x86_64 by an NMI request/acknowledgement
  (`tlb_shootdown.c`, `test_tlb_shootdown`), aarch64 by broadcast `TLBI ...IS`.
  `linmem_slot_decommit` invalidates everywhere before freeing a frame
  (`test_linmem_slots`), and device windows are reference-counted and released
  when their last driver is reaped (`test_device_window`, `test_capability`).
  Booted check: `debug.tlb_shootdown_test=1` (`tests/test_tlb_shootdown.py`).
  Remaining consumer: page-table reclaim of an address space while another CPU
  still runs on it, which nothing does today.
- [ ] [BUG][P2] Moved to #171: Process manager is classified as a poller, so work stealing never moves it off a busy CPU
- [ ] [BUG][P2] Moved to #172: fs-wfs drives each file operation in a busy wait
- [x] [CLEANUP][P3] Retire the `shmem` subsystem in favour of a single
  `xfer_buffer` sharing mechanism. DONE. The eight `shmem_*` host calls, both
  runtime shims, the native-driver `shmem_*` hooks, the `mm_shared_*` registry,
  `MEM_REGION_SHARED` and the kernel ring-3 shmem tests are all gone, and no
  source file mentions shmem in any case.
  What it took beyond deleting call sites, recorded because each was a design
  decision rather than a port:
  - The window surface INVERTED: `GFX_IPC_ALLOC_SHARED_BUFFER` had the
    compositor allocate and grant, which the transfer-buffer contract forbids.
    `GET_SURFACE_SPEC` / `ATTACH_SURFACE` / `DETACH_SURFACE` put the client on
    the owning side; DETACH is load-bearing because there is no unborrow
    notification and the compositor's mapping comes from a pool every native
    service shares.
  - The damage list moved INSIDE the surface (`PRESENT_WINDOW` arg3 is now a
    byte offset), so it needs no second buffer, borrow or grant.
  - The font protocol needed a descriptor: `RASTER_INTO` carries six
    independent values, past the four opcode words, so both it and `MEASURE`
    now pass `font_raster_request_t` in a caller-owned buffer with the UTF-8 run
    behind it. `FONT_IPC_RASTER_GLYPH_REQ` was deleted outright -- it granted a
    service-owned scratch to the caller and had no callers left.
  - Every write-back call disappeared. The mapping IS the buffer's frames on
    both runtimes, so libui's per-present full-window `memcpy(p, p, n)` (~1.9 MB
    for an 800x600 window, inside a hostcall) is simply gone.
  - Host-call ids are now assigned from list order rather than written by hand,
    since the id already WAS the position; that is what makes a removal a
    deletion instead of a renumbering chore.
- [ ] [FEATURE][P2] Moved to #173: Add `xfer_buffer_map_borrow`
- [ ] [BUG][P2] Moved to #174: `xfer_buffer_acquire` hands out frames without zeroing them
- [ ] [FEATURE][P2] Moved to #175: Move native `.wap` services from ring 0 to the ring-3 native execution path
- [ ] [FEATURE][P2] Moved to #176: Run the wasm3 interpreter at CPL=3 via a ring-3 trampoline
- [ ] [ENHANCEMENT][P2] Moved to #177: Finish ring-3 hardening TODOs
- [ ] [ENHANCEMENT][P2] Moved to #178: Tighten the broadened page-fault reason back to `EXEC_VIOLATION`-only
- [ ] [ENHANCEMENT][P2] Moved to #179: Introduce allocation intents and drop the low-memory DMA constraint from stacks and page tables
- [ ] [FEATURE][P2] Moved to #180: Decide and implement kernel reachability beyond the current 512 MB low window
- [ ] [ENHANCEMENT][P2] Moved to #181: Route pointer-bearing syscall/IPC entry paths through `mm_user_range_permitted`
- [ ] [ENHANCEMENT][P2] Moved to #182: Replace the 64-slot linmem bitmap with a growable pool
- [ ] [ENHANCEMENT][P2] Moved to #183: Retire `PROCESS_MAX_COUNT` and `THREAD_MAX_COUNT` in favour of `idtable`
- [ ] [ENHANCEMENT][P2] Moved to #184: Replace the global shared-region cap and add committed/resident (RSS) accounting
- [ ] [CLEANUP][P3] Moved to #308: Wire the kernel-thread trampoline into PM launch policy and delete the legacy one
- [x] [BUG][P1] Fix the `warp_ring3_dispatch` `proc_info_stats` ctx bug. Fixed in
  1870887f1, which replaced the hand-written cases with the generated
  `wasmos_ring3_dispatch.inc`: `emit_ring3_dispatch` passes ctx as the
  (arity+1)-th argument, so `HC_PROC_INFO_STATS` (five parameters) takes it from
  `a5`. Confirmed against the generated table; no hand-written case remains.
- [ ] [FEATURE][P2] Moved to #185: Extend DMA isolation to an IOMMU domain model and non-coherent cache maintenance
- [ ] [ENHANCEMENT][P2] Moved to #186: Harden the boot and native ELF loaders with checked arithmetic


- [x] [BUG][P1] Pass `MEM_REGION_FLAG_*` to `paging_map_4k`, not raw `PT_FLAG_*`.
  Already done in 8df20d7f: `mmio.c`, `lapic.c` and `ioapic.c` map with
  `MEM_REGION_FLAG_DEVICE`, which `paging_map_4k` turns into PCD|PWT.
- [x] [BUG][P1] Apply the buffer/WARP physical-zone floor in `linmem_slot_commit`.
  It takes every frame from `pfa_alloc_pages_above(1, WASMOS_BUFFER_PHYS_LIMIT)`,
  so slot-backed linear memory of both backends stays out of the transfer-buffer
  zone (`test_linmem_slots`).
- [x] [BUG][P1] Serialize the capability table. Done in 9b875143: `g_cap_lock`
  covers every writer, and checks decide on a copy taken under it. The one
  check-then-act left -- the DMA budget, tested at reserve and charged only
  after the caller mapped the region, so two reservations outstanding at once
  could together exceed it -- is now one step: `capability_dma_charge` tests
  and charges under the lock, `dma_region_unreserve` refunds a mapping that
  failed (`test_hostcall_dma`).
- [x] [BUG][P1] Stop WARP's `g_mmap_table` from losing entries to ended processes. Its
  occupancy only rose, about two entries per WARP process that ended, so a
  session that had spawned around 90 processes filled its 256 entries and no
  module could load after that. Attributed: the two entries were the ended app's
  `vb::WasmModule` and its executable code. Apps end through `proc_exit`, which
  never returns to `pm_app_entry`'s `wasmos_app_stop`, and `pm_reap_apps` skipped
  auto-reaped and CLI-parented children, so no app run was ever torn down -- its
  module, code, ring-3 stack and root, and its copied image stayed (about 350 KiB
  per run). The reap now tears the app down (`pm_app_release_pid`), and the table
  is a growable list. `test_app_churn` (100 runs, free memory held) and
  `test_process_lifecycle`.
- [ ] [ENHANCEMENT][P2] Moved to #187: Validate the initfs higher-half alias
- [x] [BUG][P1] Give `isr_exception_1` (#DB) the `PUSH_REGS` every other user-fault stub
  performs. Without it `x86_exception_panic_frame` read the CPU frame where it
  expects the register block, so the #DB dump was garbage. Fixed; covered by
  `test_exception_dump` (`debug.exception_test=1`, a real single-step trap).
- [x] [BUG][P1] Push a zero error code in `DECL_EXC` for the vectors that do not supply
  one. `DECL_EXC` now pushes the zero slot and `DECL_EXC_ERR` serves the six
  vectors with an architectural error code (8, 10, 11, 21, 29, 30); both call
  through `CALL_C_ALIGNED`, since the two frame shapes differ in alignment.
  Covered by `test_exception_dump` (`debug.exception_test=5`, raised with `int`).
- [x] [BUG][P1] Read the interrupted RSP from `frame[4]` for kernel faults too. The
  dump now always takes the saved RSP. Covered by `test_exception_dump`, which
  raises from a stack whose top it logs and compares with kpanic's rsp.
- [x] [BUG][P1] Correct both PCI protocol GUIDs in the bootloader. Neither matched the
  UEFI spec value, so both `ConnectController` passes were silent no-ops. The
  passes live in `src/boot/efi_connect.h` and the GUIDs in `src/boot/uefi.h`;
  covered by `tests/unit/test_efi_connect.c`, whose fake firmware publishes
  handles under the spec GUIDs.
- [x] [BUG][P1] Free the previous buffer on the `EFI_BUFFER_TOO_SMALL` memory-map retry
  and on `boot_capacity` growth. Both paths reallocated without releasing, so the
  pages leaked as `EFI_LOADER_DATA` and the kernel never reclaimed them. Both
  now go through `src/boot/efi_loader_alloc.h`; covered by
  `tests/unit/test_efi_loader_alloc.c`, whose fake firmware counts live
  allocations across retries.


- [x] [BUG][P1] Free the two ring-3 trampoline pages at
  `warp_r3_teardown`. It now looks both up in the root and frees them before
  destroying it (`tests/test_teardown_leaks.py`, `debug.leak_test=1`: 8 KiB per
  cycle before).
- [x] [BUG][P1] Free the private PD/PT frames beneath a cloned low slot.
  Destroy and strip release a private low slot with `free_private_low_slot`
  (aarch64: `free_subtree` over three levels), skipping any table the kernel
  root shares, and the clone links each table as it allocates it so a failure
  frees the partial copy whole (`tests/test_teardown_leaks.py`: 4 KiB per
  process root on x86_64 before). aarch64 did not leak in practice -- its
  kernel low slot is block-mapped, so the clone has no lower tables -- and was
  fixed the same way so it cannot once it has.
- [x] [BUG][P1] Serialize `irq_mask`/`irq_unmask`. Not reachable: the PIC
  masks exist only in the PIC interrupt modes, which Kconfig keeps single-CPU
  (`WASMOS_SMP` depends on the I/O APIC), and there every writer either holds
  `g_irq_lines_lock` (interrupts masked) or runs before interrupts are enabled.
  The dependency is now documented where it is relied on and where it is set
  (`irq_x86_64.c`, `Kconfig`).
- [ ] [ENHANCEMENT][P2] Moved to #188: Pack `EFI_ADDRESS_SPACE_DESCRIPTOR`
- [ ] [ENHANCEMENT][P2] Moved to #189: Give the 64 KiB boot stack a real output section
- [ ] [ENHANCEMENT][P2] Moved to #190: Clear `bootstrap_pd_high` entries 32..511 in `_start`
- [ ] [DOCS][P2] Moved to #191: Correct `architecture/06-memory-management.md:112`

- [x] [BUG][P1] Refuse a fault against a region with `phys_base == 0` instead of
  mapping physical page 0. The fault path and `mm_ensure_user_range_mapped` take
  the page from `mm_region_backing_page`, which answers 0 for a region without
  backing, and both refuse it (`test_mm_regions`).
- [x] [BUG][P1] Balance `mm_shared_map`'s pin in `mm_shared_unmap`. Obsolete: the
  `mm_shared_*` registry was removed with the shmem subsystem in a66ede51.
- [x] [BUG][P2] Reclaim a shared region that is created and never used.
  Obsolete: `mm_shared_create` was removed with the shmem subsystem in a66ede51.
- [ ] [DOCS][P2] Moved to #192: Remove the shmem subsystem from the documents that still describe it (removed in a66ede51)
- [x] [BUG][P2] Give `capability_dma_commit` a matching release, a clamp to
  `dma_max_bytes`, and an overflow check. Replaced by `capability_dma_charge`,
  which refuses a charge past the budget (no wrap: it compares against the
  remainder) and `capability_dma_refund` for an abandoned reservation. A region
  that was mapped stays pinned until the context is reaped, which releases the
  whole record, so a successful charge needs no release.
- [ ] [ENHANCEMENT][P2] Moved to #193: Make `kernel_boot_run_low_slot_sweep_diagnostic` behave like its name
- [ ] [CLEANUP][P3] Moved to #309: Remove the dead duplicate-arm branch in `paging.c`
- [ ] [CLEANUP][P3] Moved to #310: Resolve the unused serial driver-hook surface
- [ ] [CLEANUP][P3] Moved to #311: Remove or wire up `g_mem_service_reply_endpoint`
- [ ] [BUG][P3] Moved to #312: The early-log host calls copy the kernel log without the serial lock
- [ ] [BUG][P3] Moved to #313: Two stats/trace-only races on SMP

## Scheduler, Threads, and IPC

Source: `architecture/07-scheduling-and-preemption.md`,
`architecture/08-threading-and-lifecycle.md`,
`architecture/09-process-and-ipc.md`, `architecture/29-threadable-scheduler.md`,
`architecture/30-ipc-direct-switch.md`, `architecture/32-coroutines-futures-promises.md`,
and `architecture/33-completion-ports.md`.

- [ ] [BUG][P1] Moved to #136: Honour a pending reschedule on the return from a syscall

- [ ] [BUG][P2] Moved to #194: `test_process_lifecycle_smp2` intermittently panics with `spawn publish NEW->LIVE failed`

- [ ] [BUG][P1] Moved to #137: The process manager drops a reply that meets a full client queue

- [ ] [FEATURE][P2] Moved to #195: Add scheduler/process observability
- [ ] [FEATURE][P2] Moved to #196: Define a scheduler fairness/budget policy for the wired priority bands
- [ ] [FEATURE][P2] Moved to #197: Surface futex to userspace
- [ ] [ENHANCEMENT][P2] Moved to #198: Promote libsys event-loop intents into the shared future/promise contract
- [ ] [CLEANUP][P3] Moved to #314: Remove the legacy `process_block_on_ipc` shim
- [ ] [DOCS][P2] Moved to #199: Reconcile `architecture/30-ipc-direct-switch.md` with the futures model, or drop it
- [ ] [FEATURE][P2] Moved to #200: Define a PM-mediated cooperative lifecycle-control protocol over IPC
- [ ] [ENHANCEMENT][P2] Moved to #201: Normalize request-id validity across WASM and native `libsys`
- [ ] [BUG][P1] Moved to #138: Bound console-backed libc `read`/`write` counts to the `int32_t` ABI limit
- [ ] [FEATURE][P2] Moved to #202: Design runtime locking/reentrancy before true WASM parallelism or hard coroutine preemption
- [ ] [FEATURE][P2] Moved to #203: Implement completion ports (`architecture/33`, design proposal only)
- [ ] [FEATURE][P2] Moved to #204: Green-thread coroutine runtime (`architecture/32` §52, spike)


- [x] [BUG][P1] Make the `IPC_CALL` request-id counter atomic and lock the per-pid slot
  table. Ids are drawn by an atomic fetch-add that skips 0, and
  `g_syscall_ipc_call_lock` covers claiming and reaping a slot, its pending
  ring, and the check-then-create of its reply endpoint (which raced between
  the threads of one process and leaked an endpoint per loss).
  `test_syscall_ipc` K18-K20 were red first: duplicate ids, lost slot claims,
  and a torn pending count that hung the ring scan.
- [x] [BUG][P1] Bounds-check `line` in `irq_sharing_register/ack/unregister/dispatch/
  has_sharers`. Each now takes the table's `line_count` and refuses a line at
  or past it (`test_irq_sharing`). Today's callers already bounded the line;
  the module no longer relies on it.
- [x] [BUG][P1] Serialize `kenv_set`/`kenv_unset`. Done in c8ae1df3: every
  lookup and change of the store holds `g_kenv_lock`.
- [x] [BUG][P1] Release the process slot on every `process_spawn_as_internal`
  failure after the `->NEW` claim. Each failure now goes through
  `process_spawn_abandon` (NEW -> ZOMBIE -> REAPING, then `process_reap`), which
  frees what the spawn had built and publishes DEAD
  (`test_process_lifecycle`, a failed spawn gives its slot back).
- [x] [BUG][P1] Sweep select sets on owner death. `ipc_endpoints_release_owner`
  now releases the context's select sets through `idtable_release_owner`, with
  the same teardown `ipc_select_destroy` runs (`test_ipc` S28).
- [ ] [ENHANCEMENT][P2] Moved to #205: Initialise `g_user_mutex_lock` with `ksync_spinlock_init`
- [ ] [CLEANUP][P3] Moved to #315: Remove `process_t::wait_event` and `process_t::wait_target_pid`
- [ ] [CLEANUP][P3] Moved to #316: Resolve `thread_find_main_for_pid`
- [ ] [CLEANUP][P3] Moved to #317: Retire `poll_watcher_t::user_data` and the never-signalled `POLL_EV_*` flags

- [ ] [ENHANCEMENT][P2] Moved to #206: Make `ipc_endpoint_owner_context` distinguish its outcomes

- [ ] [CLEANUP][P1] Moved to #139: Retire blocking IPC call sites and delete the primitives only they use
- [ ] [ENHANCEMENT][P3] Moved to #318: `sched_event`'s timeout scan reads other CPUs' thread state without the table lock

## Runtime, Packaging, and Service Discovery

Source: `architecture/13-runtime-and-packaging.md`,
`architecture/14-libsys-and-service-runtime.md`, and
`architecture/15-drivers-and-services.md`.

- [ ] [BUG][P2] Moved to #207: The wamos-script broker is started only by a kernel self-test
- [ ] [FEATURE][P2] Moved to #208: Give the non-C entry shims a real `argv`
- [ ] [FEATURE][P3] Moved to #319: Carry the program name in the startup contract so `argv[0]` can be one
- [ ] [CLEANUP][P3] Moved to #320: Retire the hand-rolled argument tokenizers now that `wasmos_startup_argv` exists
- [ ] [ENHANCEMENT][P2] Moved to #209: Close the remaining WARP refinement TODOs (host-call coverage itself is broad)
- [ ] [FEATURE][P2] Moved to #210: Make WARP multithreaded WASM functional or explicitly unavailable
- [ ] [BUG][P1] Moved to #140: Fix or confirm the WARP ring-3 delegated-executor argv coherence bug
- [ ] [BUG][P1] Moved to #141: Restore prior linear-memory PTEs on a wasm3 `xfer_buffer` unmap
- [ ] [ENHANCEMENT][P2] Moved to #211: Replace the wasm3 parent-name spawn heuristic with explicit per-process identity
- [ ] [BUG][P1] Moved to #142: Track native VM `malloc`/`free` per PID so a reaped process's heap is reclaimed
- [ ] [FEATURE][P2] Moved to #212: Complete executable-broker handoff
- [ ] [FEATURE][P2] Moved to #213: Finish service-class discovery lifecycle
- [x] [BUG][P1] Stop a manifest from granting itself privileged capabilities.
  Packages are signed: every `.wap` the build packs ends in an Ed25519
  signature (`libs/monocypher`), and the kernel grants a manifest capability
  beyond `ipc.basic` only to a package that verifies against the key it was
  built with. A kind that acts on requests (`system.control`, `svc.control`,
  `spawn.grant`, `console.owner`, `subsystem.register`, `svc.class`,
  `pci.config`, `rtc.efi`, `inventory.*`) is granted only when the requester
  holds it or holds `spawn.grant`, which closes the deputy case (`svc` started
  by anyone); the shell holds `svc.control` to run `svc`. Hardware kinds need
  only the signature. `tests/test_signed_packages.py`, `test_capability`,
  `test_wasmos_app_deps`; architecture/10 "Signed Packages".
- [ ] [FEATURE][P1] Moved to #143: Supervise the storage and network chains
- [x] [BUG][P3] Let a restarted PCI driver that falls back to INTx get its
  interrupts back. Fixed: `PCI_IPC_INTX_ENABLE_REQ` (pci-bus) turns bus
  mastering on and clears INTx Disable for the function's driver; virtio-blk
  and virtio-rng send it on their INTx path without waiting and hold their
  work until the answer (`VirtioBlkIntxFallbackTest`, `vectors=0`). The
  virtio-rng case has no failing test: its fill polls the used ring between
  timed waits, so under QEMU it completed without the interrupt. virtio-net
  sends it too since it is supervised (`NetStackDriverRestartIntxE2ETest`,
  likewise passing without it: its INTx path drains RX on a timer).
- [ ] [FEATURE][P3] Moved to #321: A one-step operator restart for supervised units (`svc restart`)
- [x] [TEST][P3] The shell stopped echoing input once, in the wasm3_smp CLI
  suite, right after `svc retract sv-par` in `test_supervisor.test_8a` returned
  to the prompt; the following four tests in that session failed on
  "was never echoed". No panic was logged, and four further runs of
  `test_supervisor` on wasm3_smp passed. Attributed, not reproduced: the
  serial driver lost messages until `5c366eca7` (#92), whose AssemblyScript
  `EventLoop.rearmMessage()` dropped the first of two messages dispatched in
  one pump turn and served the second twice. A lost `SERIAL_DRIVER_WRITE_REQ`
  leaves the vt waiting on a reply that never comes, which stops the console
  for good -- the symptom here. Reopen if it recurs on a tree with #92; then
  capture the vt's and the cli's state (`ps`, the syslog) before teardown.
- [ ] [TEST][P3] Moved to #322: QEMU itself crashed in CI (SIGSEGV under MTTCG)
- [x] [TEST][P2] `test_wfs_clean_unmount.test_a_clean_halt_leaves_the_volume_clean_and_writable`
  waited only on COM1 for `[fs-wfs] unmounted clean`. In run 45641713306
  (`filesystem` on `x86_64_warp_smp`, PR #81) the line was in the kernel log
  and the machine had powered off, but COM1 -- drained by the vt, which stops
  forwarding as the system goes down -- never carried it. The test now accepts
  the line on either port. The earlier reports below fit the same cause.
  It stalled once in CI (run 45066741384, `filesystem` on `wasm3_smp`, the PR
  that made fs-wfs a supervised unit): the shutdown logged `order 1: fs-wfs`
  and fs-wfs never logged `unmounted clean` within 30 s; nothing was killed or
  restarted. The rerun, two local filesystem batteries and two further local
  runs passed. Not attributed: fs-wfs's shutdown path neither waits on another
  service nor depends on its spawner. It recurred in run 45270304762
  (`filesystem` on `x86_64_warp_smp`, PR #73, which does not touch fs-wfs,
  WFS or the shutdown order): again `order 1: fs-wfs`, and this time
  `[fs-wfs] unmounted clean` did arrive, after the test had stopped waiting;
  the rerun passed. If it recurs, capture where fs-wfs's sync task stands (the
  block request in flight, `ps`) before the session is torn down.
- [x] [TEST][P2] `test_supervisor.test_9b_a_killed_vt_brings_the_shell_back`
  failed once in a local `boot-and-init` battery on `x86_64_wasm3_smp` (PR #73):
  after `svc kill vt` the supervisor restarted vt and cli@tty1, the new shell
  printed its banner and prompt, and the `echo vt-came-back` typed on serial was
  never echoed. Serial input did not reach the new shell, so the likely window is
  the restarted vt's serial binding against the new shell's first read. The test
  alone passed 4/4 and the battery rerun passed. Not attributed: the PR changes
  only how vt follows a framebuffer mode change, which this test does not make.
  Attributed, not reproduced: a restarted vt binds serial input by sending
  `SERIAL_IPC_SUBSCRIBE_REQ` (`vt_main.c`) alongside its first writes, and
  until `5c366eca7` (#92) the serial driver's AssemblyScript event loop dropped
  the first of two messages dispatched in one pump turn. A dropped subscribe
  leaves input routed to nobody while the banner and prompt still print --
  exactly this failure. Reopen if it recurs on a tree with #92; then capture
  vt's serial-bound slot and cli@tty1's reader registration
  (`VT_IPC_REGISTER_WRITER`/`READ_REQ`) before teardown.
- [ ] [FEATURE][P3] Moved to #323: Tie a unit's lifetime to its submitter, and device-manager's units to their device
- [ ] [ENHANCEMENT][P3] Moved to #324: Opt the boot services into liveness probes
- [ ] [ENHANCEMENT][P3] Moved to #325: Bound reboot loops under `supervisor.on_critical=reboot`
- [ ] [TEST][P2] Moved to #214: Exercise a keyboard and a mouse driver restart end to end
- [ ] [TEST][P2] Moved to #215: Boot with the start order permuted
- [ ] [CLEANUP][P2] Moved to #216: Replace the remaining polling startup lookups with name watches
- [ ] [CLEANUP][P2] Moved to #217: Retire device-manager's READY-gated synchronous driver spawns
- [ ] [FEATURE][P3] Moved to #326: Warn when a service looks up or awaits a name its `[deps]` do not declare
- [ ] [ENHANCEMENT][P3] Moved to #327: Read units from unit files instead of `sysinit.rc` `service` lines


- [ ] [BUG][P1] Moved to #144: Bound `argc` in `wasm_driver_call` before marshalling
- [ ] [CLEANUP][P3] Moved to #328: Retire or build `wasm_chardev.c`
- [x] [BUG][P1] Fix `freeAlignedMemory` in the AOT host shim. `allocAlignedMemory`
  now maps a header page carrying the mapping's length in front of each block,
  `freeAlignedMemory` unmaps the whole mapping from it, `reallocAlignedMemory`
  frees through it, and `allocVirtualMemory` is a plain mapping that
  `freeVirtualMemory` releases (`test_warp_aot_host_mem`).
- [x] [BUG][P1] Replace the WARP C++ compat stubs that return silently wrong values
  with either a correct implementation or a hard failure.
  `numeric_limits<T>` has no primary definition, so an unspecialised T is a
  compile error, and the specialisations name the fundamental integer types, so
  `size_t` and `uint64_t` resolve on every target (on Darwin `size_t` fell
  through to the zero answer). `is_convertible` is the compiler's
  implicit-conversion built-in. `std::function` accepts only a callable whose
  signature matches, and its `operator()` is deleted
  (`test_warp_compat_traits`). `compat/sstream`, `compat/sys/mman.h`,
  `compat/unistd.h` and `warp/posix_kernel.c` are removed, and `compat/cstdlib`,
  `compat/sys/signal.h` and `compat/errno.h` no longer declare `realloc`,
  `sigaction` or `errno`: nothing in the kernel build included, linked or read
  them, so a use of `mprotect`, `posix_memalign`, `realloc`, `sigaction`,
  `errno` and the rest is now a compile error instead of a call that silently
  does less. `free` moved to `warp/linker_stubs.cpp`. The same false W^X
  success was in `MemUtils::setPermissionRX`/`RW`/`RWX`, which returned 0
  without changing anything; nothing calls them, so they are left undefined and a
  reference fails the kernel link (the W^X feature itself is the P2 entry
  below).
- [x] [BUG][P1] Resolve the `std::terminate` ODR violation. `compat/exception`
  only declares it; the one definition is `warp/cxx_abi.cpp`'s, which panics
  with `std_terminate_panic` whichever translation unit calls it.
- [ ] [BUG][P1] Moved to #145: Make `realloc(ptr, 0)` free and return NULL in the wasm3 shim
- [ ] [ENHANCEMENT][P2] Moved to #218: Reconcile guest-observable wasm3/WARP behavioural divergences, or document them as ABI
- [ ] [FEATURE][P3] Moved to #329: Atomic read-modify-write for guests

## ABI, Code Generation, and Error Handling

Source: `architecture/34-abi-idl-and-error-model.md`.

The IDL surfaces (`abi/errors.yaml`, `abi/hostcalls.yaml`, `abi/opcodes.yaml`,
`abi/constants.yaml`) and their generators are in place, swapped into the kernel,
both runtimes, the AOT tool and all five guest languages, and guarded by the
`quality` re-gen check; `STATUS.md` records that baseline. What remains is the
tail.

- [ ] [ENHANCEMENT][P3] Moved to #330: Extend the typed request/reply stub generator beyond the `rtc` proof of concept
- [ ] [CLEANUP][P2] Moved to #219: Convert `libui.h` from its 0/-1 convention to packed error codes
- [ ] [CLEANUP][P3] Moved to #331: Unify the transport axis
- [ ] [BUG][P2] Moved to #220: Make the ABI re-gen check fail loudly when PyYAML is missing rather than skipping

- [ ] [ENHANCEMENT][P2] Moved to #221: Widen the advisory `-1` lint


- [x] [BUG][P1] Match replies by request id in the Zig, Rust and Go `ipc.call`. All three
  returned the first message arriving on the shared managed reply endpoint; they
  now accept only this call's request id from the endpoint the request went to,
  as C does, and discard everything else. Covered by `tests/unit/test_ipc_call.rs`,
  `tests/unit/test_ipc_call.zig` and `testIPCCallMatchesItsReply` in
  `tests/unit/test_wasm_coroutine.go`, each against a fake mailbox that queues a
  stale or an impostor message ahead of the answer. Each also registers
  `ipc_peer_await` on the server before sending and ends with `PeerGone` on
  `WASMOS_NOENT` or a hangup naming the server, as C does, so a server that dies
  before answering no longer blocks the caller forever (same tests).
- [ ] [BUG][P2] Moved to #222: Match the reply source in the AssemblyScript `ipc.call` as well
- [x] [BUG][P1] Add `//go:linkname` beside `//go:extern` on `wasmFutureThen` and the four
  `wasmIPCFuture*` declarations. Without both, the symbols stayed undefined at
  link, so `Future.Then` and the `IPCFuture` methods failed to link for any Go
  guest that used them. Covered by `testThenAndIPCFutureReachC` in
  `tests/unit/test_wasm_coroutine.go`, the first caller of each.
- [ ] [BUG][P1] Moved to #146: Replace the remaining boundary-crossing bare `-1` codes with packed error codes
- [ ] [DOCS][P2] Moved to #223: Correct `BLOCK_ABOVE_4G`'s documented threshold
- [ ] [BUG][P1] Moved to #147: Reconcile the wrong-owner code in `socket.c`
- [ ] [CLEANUP][P3] Moved to #332: Resolve the duplicate mutex API
- [ ] [BUG][P1] Moved to #148: Correct or replace `logf`'s accuracy claim and implementation


- [ ] [BUG][P1] Moved to #149: Align the wasm and native coroutine completion polarity
- [ ] [BUG][P1] Moved to #150: Guard group reuse and partial registration in the wasm coroutine runtime
- [ ] [ENHANCEMENT][P2] Moved to #224: Reconcile the remaining wasm/native `libsys` divergences
- [ ] [ENHANCEMENT][P2] Moved to #225: Add a `wasmos_sys_event_loop_destroy`
- [ ] [DOCS][P2] Moved to #226: Correct `ipc_last_field` in `abi/hostcalls.yaml` (~line 132)
- [ ] [DOCS][P2] Moved to #227: Document the argument layouts missing from `abi/opcodes.yaml`
- [ ] [DOCS][P2] Moved to #228: Correct `wasm_driver.h`'s claim about `wasm_driver_call_entry` and `entry_argc` > 4

- [ ] [CLEANUP][P1] Moved to #151: Retire the packed-args spawn and service-registration path for the descriptor form

- [ ] [ENHANCEMENT][P3] Moved to #333: Decide what the generated cause-chain helpers are for, or drop them

- [ ] [ENHANCEMENT][P3] Moved to #334: Let a device-manager rule express alternatives

- [ ] [ENHANCEMENT][P3] Moved to #335: Device-manager rules cannot match subclass 0xFF (`MATCH_ANY_U8` is the wildcard)

- [ ] [CLEANUP][P2] Moved to #229: Generate the POSIX libc constants; they are hand-copied into four languages today

- [ ] [CLEANUP][P2] Moved to #230: Generate the gfx protocol values and move gfx/fb opcodes to `abi/opcodes.yaml`

- [ ] [CLEANUP][P3] Moved to #336: Generate the remaining cross-service values in `wasmos_driver_abi.h`

- [ ] [CLEANUP][P3] Moved to #337: Generate the capability-grant flags and font ids

## Filesystems and Storage

- [ ] [BUG][P1] Moved to #152: `FS_IPC_READ_PATH_REQ` silently truncates files larger than one transfer buffer

- [ ] [BUG][P1] Moved to #153: CLI command lookup fails transiently moments after resolving

- [x] [ENHANCEMENT][P2] Route the ATA secondary channel's interrupt (IRQ 15).
  Done. Both channels now take interrupts; the only thing that polls is a channel
  that has explicitly fallen back after its drive failed to assert.

  The comment that had justified polling claimed routing line 15 "would mean
  telling two lines apart from one event and acking the right one". The kernel
  already named the line: `irq_ops_deliver` sets `irq_msg.request_id = line`,
  `ipc_drain` records the message, and `irq_register` / `irq_ack` are per-line.
  `ata_service_irq` discarded the message with `wasmos_ipc_drain` and acked a
  hardcoded constant, which is what made it look impossible. No kernel or ABI
  change was needed.

  The subtle part, recorded because it is what makes two lines on one endpoint
  safe: an event must be handled per MESSAGE, not per drain. The old code drained
  the queue and acked once, which with two lines would ack one and leave the
  other masked -- the disk dead, the hazard the old comment named.

- [x] [BUG][P1] `fs_wfs` could not start under wasm3: its entry export declared
  four parameters and the process manager always calls an entry with argc 0, so
  the driver died at its entry call and the block rule respawned it nine times
  before giving up -- `/wfs` never mounted under the DEFAULT runtime, and every
  test that read it reported `fs failed`. Fixed by declaring `initialize(void)`,
  which `fs_fat` and `fs_init` already do. Reproduced both ways on a wasm3_smp
  tree: 9 respawns and 0 mounts without the fix, 0 and mounted with it.
- [x] [BUG][P1] The QEMU battery matrix ran ONE runtime, so a whole class of
  defect was invisible to CI: WARP does not enforce entry-export arity and
  wasm3 does, which is how the `fs_wfs` defect above shipped with CI green
  while every `/wfs` test failed. `tests/batteries.json` now carries a
  `runtimes` list beside the batteries and `.github/workflows/ci.yml` builds
  its matrix from the cross product, so every QEMU battery runs under both
  runtimes and each cell asserts the runtime it actually linked from the boot
  marker.

- [ ] [ENHANCEMENT][P2] Moved to #231: Make `scripts/make_wasmos_app.c` refuse an entry export whose arity is not zero

- [ ] [ENHANCEMENT][P2] Moved to #232: Give a guest a way to reach truncation at an arbitrary size
- [x] [BUG][P3] `mount` named every WFS volume `fs-fat`. Fixed: a backend now
  reports its own `FS_TYPE_*` in `FSMGR_IPC_BACKEND_INFO_RESP` arg1 and the
  listing names a filesystem from that alone (`fsmgr_backend_fs_name`, one lookup
  row per type), so the kind no longer decides a display name. initfs reports
  `FS_TYPE_INITFS` rather than being recognised by its kind, so a devfs or sysfs
  needs no branch either. The same missing identity had made the ROOT filesystem
  the first block-backed backend in slot order, which is now selected by mount
  name; and `FSMGR_BACKEND_BOOT` was renamed `FSMGR_BACKEND_BLOCK`, since reading
  it as "the volume booted from" is what produced both defects.
  `tests/unit/test_fs_manager_backends.c` plus the `mount` cases in
  `tests/test_device_manager.py` and `tests/test_wfs_virtio_blk.py`.
- [ ] [BUG][P2] Moved to #233: `fs.backend` instance ids collide across block backends, so a second volume never mounts
- [ ] [FEATURE][P3] Moved to #338: Symlinks (spec §20)
- [ ] [FEATURE][P3] Moved to #339: Hard links (spec §19)
- [ ] [ENHANCEMENT][P3] Moved to #340: WFS timestamps are whatever the caller passes, and the driver passes nothing
- [ ] [ENHANCEMENT][P3] Moved to #341: Record `WFS_STATE_ERROR` when an ordinary operation finds a bad checksum
- [ ] [ENHANCEMENT][P4] Moved to #342: A full-block overwrite still reads the block first
- [x] [ENHANCEMENT][P3] WFS mount rules named a disk and a unit
  (`DRIVER=="ata", ATTR{unit}=="2"`, `DRIVER=="virtio-blk", ATTR{unit}=="48"`),
  which is what Phase 3 set out to retire. Both now match
  `SUBSYSTEM=="volume"` on fstype and uuid and differ only in identity.

- [ ] [ENHANCEMENT][P2] Moved to #234: Batch several WFS metadata operations into one journal transaction
- [x] [FEATURE][P2] Give the block ABI a flush, so a WFS journal barrier means
  what §14 says it means. `BLOCK_IPC_FLUSH_REQ` / `BLOCK_IPC_FLUSH_RESP` are
  served by both block backends -- `ata` issues ATA CACHE FLUSH, `virtio_blk`
  negotiates `VIRTIO_BLK_F_FLUSH` and issues `VIRTIO_BLK_T_FLUSH` -- and
  `wfs_txn_commit_task` awaits one at §14's steps 2, 4 and 6, with §21's replay
  awaiting one before its tail retires the replayed writes.
- [x] [FEATURE][P2] Exclusivity: a volume is claimed while it is mounted.
  `fs_wfs` sends `VOLUME_IPC_CLAIM_REQ` on mount and releases it at shutdown;
  `fsck.wfs` refuses a claimed volume, and refuses one it cannot ask about, with
  `--force` as the documented override (`architecture/37-volume-manager.md` §5).

- [ ] [ENHANCEMENT][P3] Moved to #343: Claim the FAT volumes too

- [ ] [ENHANCEMENT][P3] Moved to #344: A guest formatter must consult the claim

- [ ] [ENHANCEMENT][P2] Moved to #235: Block writes cannot be DMA transfers anywhere in the stack

- [x] [FEATURE][P2] A guest-side wrapper for `SVC_IPC_UNREGISTER_CLASS_REQ`.
  `driver.ClassRetire` (`src/libc/zig/driver.zig`): `start` sends and returns,
  `release` ends the exchange. Asynchronous, unlike every other wrapper in that
  file, because its caller is an async service whose own message loop is the
  only thing that can produce the replies its peers owe it. The reply lands at
  the caller's service endpoint as an ordinary message for its dispatcher to
  match on `request_id`, and the staged class name is held until then -- the
  process manager reads the buffer when it reaches the message, not when the
  message is sent.

- [x] [ENHANCEMENT][P2] A rescan can change what a volume IS but not make one go
  away. Closed by the partition-manager rescan
  (`PARTITION_IPC_RESCAN_REQ`, `partprobe`): a retirement withdraws the device
  from the inventory AND unregisters it from the `block` class, in that order,
  and the class half now has a guest path. The volume manager's own rescan
  still only updates a volume in place -- a whole-disk volume that should cease
  to exist because the disk gained a table is the remaining case, and it is the
  `[ENHANCEMENT][P4]` claim-overlap entry below that describes why it is
  currently prevented by suppression rather than by retirement. (Original note:
  the device manager now retires an inventory record --
  `DEVMGR_UNPUBLISH_BLOCK_DEVICE` / `DEVMGR_UNPUBLISH_VOLUME`. That note said
  "refused while a filesystem is mounted on it" and was already stale when it
  was written: the refusal was `DEVMGR_RECORD_BUSY` over
  `block_device_record_t.active_service`, which nothing sets, so it was
  unreachable and was removed rather than left as a check that always passes.
  The refusal lives with the CALLER instead -- the partition manager asks the
  volume manager whether a claim is held, which is the only live record of what
  is mounted. What was still missing is the CALLER and the class
  side: a retirement has to unregister the `block`/`volume` class entry too, and
  the guest wrapper for `SVC_IPC_UNREGISTER_CLASS_REQ` has to be built on an IPC
  future first -- the volume and partition managers are async services and must
  not block. Retiring from one of the two views and not the other is worse than
  neither, because the inventory and the class registry then disagree.

  Coverage of the retire path, stated so it is not mistaken for complete: the
  registry half is host-tested and mutation-checked -- both inventories, the
  refusals, slot reuse across repeated retire/publish cycles, the id decode, and
  which rules a retirement disarms. What remains unreached is the transfer-buffer
  READ and the reply send in `dm_handle_unpublish`, because the host stubs for
  `wasmos_xfer_buffer_read` and `wasmos_ipc_send` are inert and testing through
  them tests the stubs; the decode itself was split out (`devmgr_copy_record_id`)
  so the part with logic in it is reachable. There is no integration test either,
  since nothing sends the opcode. That closes with the caller.) The caller
  landed with the rescan: `tests/test_partition_rescan.py` drives
  `DEVMGR_UNPUBLISH_BLOCK_DEVICE` end to end, including the refusal while a
  filesystem is mounted, so the buffer read and the reply send are covered now.

- [ ] [BUG][P3] Moved to #345: `block_device_record_t.active_service` and the volume record's are never set

- [ ] [BUG][P2] Moved to #236: A rescan's mount check is a snapshot, not a reservation

- [ ] [BUG][P3] Moved to #346: A transient volume-manager prefix read failure leaves a device with no volume until reboot

- [ ] [BUG][P2] Moved to #237: Retiring a partition leaves its VOLUME published

- [ ] [ENHANCEMENT][P3] Moved to #347: A rescan drops an addition it has no slot for instead of retrying it

- [ ] [TEST][P3] Moved to #348: Nothing covers a MOUNTED partition refusing to move

- [ ] [BUG][P3] Moved to #349: A retirement whose reply never arrives strands its rescan

- [ ] [ENHANCEMENT][P4] Moved to #350: `VOLUME_IPC_IDENTIFY_REQ` takes no buffer offset, unlike every other descriptor opcode

- [ ] [ENHANCEMENT][P3] Moved to #351: Add an `fdisk` guest utility

- [ ] [ENHANCEMENT][P3] Moved to #352: Add `mkfs.wfs` as a guest utility

- [ ] [ENHANCEMENT][P4] Moved to #353: A claim does not catch the overlap it looks like it should

- [x] [BUG][P2] The partition proxy forwarded a borrow it could not lend.
  `handleTransfer` passed a client's `dst_borrow_id` through to the disk backend
  unchanged. A borrow is held per CONTEXT, so that id named a grant between the
  CLIENT and the PROXY and resolved to nothing for the disk: its zero-copy DMA
  was refused, its staged fallback wrote into a buffer it may not touch and was
  refused too, and the client got fs.IO. The proxy reborrows to the disk now.

- [x] [BUG][P2] The kernel's broker self-test yield-spun on a service from
  `/boot`. `broker_spawn_request_entry` returned `PROCESS_RUN_YIELDED` until
  `font-service` was ready -- ~10^6 dispatches, and load on the bring-up it was
  waiting for. `process_notify_ready` broadcasts on a scheduler event now and
  `process_wait_for_ready_change` parks on it.

- [x] [BUG][P2] `pm_recv_fs_reply` waited without a deadline, so a filesystem
  that accepted a spawn read and then died parked the PROCESS MANAGER for the
  rest of the boot -- every process blocked, fs-manager idle, no fault to look
  at. It gives up after PM_FS_REPLY_TIMEOUT_MS and the spawn fails with a reason
  its caller can report.
  `ipc_endpoint_wait_for` returns IPC_OK whether it was woken or timed out, so
  the deadline is kept by the caller in ticks; the wait's own timeout only bounds
  one sleep.

- [x] [ENHANCEMENT][P2] `/boot` mounts from `SUBSYSTEM=="volume", ATTR{boot}=="1"`
  -- the volume the FIRMWARE loaded this system from, carried from the
  bootloader's own device path through `boot_info` v5 and the `boot.partition`
  kernel-environment variable. NO mount rule names a disk any more.

- [x] [ENHANCEMENT][P2] Deleted `fat_try_parse_mbr`, the last partition-table
  reader outside the partition manager, with `fat_mbr_entry_t` and `tried_mbr`.
  Every mount names a VOLUME, so fs_fat is handed a device whose LBA 0 is a boot
  sector and anything else there is a fault.

- [ ] [BUG][P3] Moved to #354: The SMP scheduler stress test can panic with a corrupted dispatch context

- [ ] [ENHANCEMENT][P4] Moved to #355: Drop `fat_mount_t.boot_lba`, which is always 0
- [ ] [FEATURE][P2] Moved to #238: Complete initfs zero-copy mapping with an explicit entry-offset ABI
- [ ] [ENHANCEMENT][P2] Moved to #239: Refetch fs-manager boot metadata out-of-band to remove a nested sync `DEVMGR_QUERY_MOUNT_REQ`
- [ ] [TEST][P2] Moved to #240: Expand FAT coverage deliberately
- [ ] [FEATURE][P2] Moved to #241: Evaluate additional filesystems and dynamic mount lifecycle
- [ ] [ENHANCEMENT][P3] Moved to #356: Widen file offsets past 2 GiB across the FS ABI
- [x] [BUG][P1] A spawned utility did not inherit its spawner's working
  directory, and a fallback in fs-manager hid it for every mount except the first
  boot-kind one. FIXED: the working directory is now a full canonical VFS path
  owned by fs-manager.

  fs-manager held a working directory as `(mount, depth)` and forwarded a
  relative name to a backend UNRESOLVED, choosing that backend by falling back to
  `backend_first_of_kind(FSMGR_BACKEND_BLOCK)` when the client had none. For
  `/boot` and `/init` that fallback is the correct backend, so relative `cat`
  worked there BY ACCIDENT; for any other mount the request went to the wrong
  backend, which answered NOT_FOUND, and the real backend was never asked. The
  fallback was the missing check: it turned "this client has no working
  directory" into a plausible answer instead of an error, which is why the broken
  inheritance stayed invisible while there was only one non-root mount.

  What landed: `fs_client_state_t` carries the full path (`fsmgr_cwd_join`
  canonicalizes, host-unit-tested in `tests/unit/test_fs_manager_path.c`), every
  client path is joined onto it before routing, `FSMGR_IPC_CLONE_CWD` copies the
  path rather than a `(mount, depth)` pair, and choosing a backend moved out of
  "this client named no mount" and into routing an ABSOLUTE path
  (`route_absolute_path`), where a first segment matching no mount means the boot
  volume as the root filesystem — the spelling `/system/utils/ip` and
  `/apps/calculator` rely on, and a rule rather than a guess.
  `FS_IPC_CHDIR` reports the resolved path back to the client, so the CLI's
  `g_cwd` is adopted rather than re-derived and a prompt cannot disagree with the
  FS layer. A path-less `READDIR` is preceded by a re-assertion of the requesting
  client's directory, because a backend holds one current directory per
  fs-manager connection and cannot tell two clients apart.

  Two tests changed shape rather than expectation. `test_cat_startup`
  (`tests/test_cli.py`) named no directory and passed via the fallback; it now
  states the one its relative name is resolved against, like every other case in
  that file. `test_reading_a_file_by_relative_name`
  (`tests/test_wfs_mount_read.py`) was marked `expectedFailure`, which reported
  the battery green over a live bug; the marker is gone and the test is a plain
  passing case.

- [x] [BUG][P2] `FS_IPC_CHDIR_REQ` packed its target into arg0..arg3, capping a
  path component at 15 bytes plus a NUL. FIXED: the target travels as a path in a
  transfer buffer, `arg0` = length / `arg2` = buffer id / `arg3` = the grant, the
  same transport `FS_IPC_OPEN_REQ` uses.

  A directory whose name was longer could not be expressed at all: the request
  arrived TRUNCATED, the lookup missed, and the client was told the directory did
  not exist rather than that its name did not fit — and a truncated name could
  also match a DIFFERENT directory sharing the first 15 bytes. Depth is no longer
  capped either, so `cd /boot/foo/bar` is one request; the CLI's
  `PENDING_CD_CHAIN` split, which hit the same packing limit on each piece, is
  deleted along with the CLI's duplicate path normalizer. fs_wfs resolves the
  target through the same path walker OPEN uses (255-byte `WFS_NAME_MAX` names
  included), fs_fat reads it into a `FAT_MAX_PATH` buffer and reports
  PATH_TOO_LONG rather than NOT_FOUND for a component that does not fit, and
  fs_init reads it through `copy_path_from_xfer_buffer`. Covered by
  `test_cd_into_a_directory_whose_name_exceeds_fifteen_bytes` and
  `test_cd_a_deep_path_in_one_command`.

- [ ] [FEATURE][P3] Moved to #357: Widen the orderly shutdown beyond WFS

- [x] [BUG][P2] A WARP SMP app can start with its linear memory still a legacy
  contiguous block and then fail the ring-3 dual map: `[warp] r3 linmem: no
  tracked allocation for the base`, `dual-map failed`, start failed. Seen once
  in CI (PR #91, networking battery, x86_64_warp_smp: fs-init, so the
  supervisor halted the boot); six local boots of the same tree were clean.
  Root cause: `g_mmap_table` (`mem_utils_kernel.cpp`) had no lock, and
  `allocPagedMemory` claimed a slot before filling it, so two CPUs allocating
  at once could take the same slot and erase one allocation's entry. The table
  is now locked (`test_warp_mem_tracking`, plain and TSan). Publishing a
  contiguous block is not itself the fault: a boot publishes eight modules
  (native-call-min, init-smoke, chardev-server, chardev-client, uart16550,
  keyboard, mouse, rtc) that way, because their linear memory first grows after
  start and moves into its slot only then. Refusing an unslotted block would
  refuse them.
- [ ] [BUG][P2] Moved to #242: `run-qemu-test` flakes about 1 run in 3 on WARP, in two shapes

- [x] [BUG][P2] A QEMU CLI test failed with "'<cmd>' was never echoed" when a
  service's log line landed in the middle of the CLI's echo. Service logs and
  the CLI share the serial console, and klog writes whole lines while the CLI
  echoes keystroke by keystroke, so CI run 43608707742 (wasm3_smp, `filesystem`
  battery) read `fs_leave_open /[net-stack] tls: no CA trust store` then
  `leakfds/held 8` and timed out against a healthy guest.
  Fixed in the harness: `find_echo` in `scripts/qemu_test_framework.py` accepts
  whole bracket-tagged log lines between echoed bytes and nothing else, and
  `QemuSession.send_command` returns where the echo ends. Every CLI helper that
  matched with `expect_from(mark, needle)` now searches from that offset, which
  also stops a prompt or needle from matching the line that carries the
  command text. Regression test: `tests/test_cli_echo_match.py` (host-tools).
  The source is fixed too: the vt now owns serial and its per-slot merge
  (`vt_outmux`) never emits a log line inside an open input line. What can still
  split an echo is only what bypasses the vt: the kernel's direct transmit of
  text a full console ring cannot take, and unlocked panic/NMI output such as the
  harness's own `[diag]` stall dumps.
- [ ] [ENHANCEMENT][P3] Moved to #358: Widen the block layer's 32-bit LBA


- [ ] [TEST][P2] Moved to #243: Mount a volume whose `bytes_per_sector` is not 512

- [ ] [ENHANCEMENT][P3] Moved to #359: Let a slot run longer than one cluster span a GROWN directory



## Device Drivers and Input

Source: `architecture/16-device-manager-and-bus-enumeration.md`,
`architecture/17-console-io-and-character-device.md`, and
`architecture/21-virtual-input-testing-via-virtio-serial.md`.

- [ ] [FEATURE][P2] Moved to #244: Implement virtio-serial queue setup and byte-stream IPC
- [ ] [FEATURE][P2] Moved to #245: Build the `virt-input` service and host bridge on virtio-serial
- [ ] [FEATURE][P2] Moved to #246: Wire parsed device-manager rules into runtime bind/unbind/mount policy
- [ ] [ENHANCEMENT][P2] Moved to #247: Split an `irq.configure` capability from `irq.route`
- [ ] [ENHANCEMENT][P2] Moved to #248: Preserve each driver's declared IRQ capability mask instead of granting IRQ 14/15
- [ ] [CLEANUP][P3] Moved to #360: Remove the dead DMA-window defaulting in the `PROC_IPC_SPAWN_*_CAPS` handlers
- [ ] [CLEANUP][P3] Moved to #361: Consolidate the per-file `PAGE_SIZE` definitions into one shared header
- [ ] [ENHANCEMENT][P2] Moved to #249: Size the device-manager rules-file read from STAT instead of `DEVMGR_RULE_TEXT_CAP`
- [ ] [FEATURE][P2] Moved to #250: Add hotplug/event publication and future bus providers (USB/virtual)


- [ ] [BUG][P1] Moved to #154: Correct 12-hour RTC decoding
- [x] [BUG][P1] Add the producer-lapped snap-forward to the PCI framebuffer's console-ring
  drain. Obsolete: neither framebuffer driver drains the console ring any more
  (everything they paint arrives as FBTEXT IPC from the vt), and both now run
  the one shared server, `src/drivers/gpu/framebuffer/fbtext_server.c`.

## Networking

Source: `architecture/22-networking-virtio-net-and-stack.md`.

Baseline done and e2e-validated: virtio-net driver, netif bring-up, UDP,
TCP client (connect/stream/close) and server (listen/accept/echo) over rings,
DHCP/static addressing, DNS (`NET_IPC_RESOLVE`), and a verifying TLS 1.2 client.
Remaining:

- [ ] [BUG][P2] Moved to #251: net-stack intermittently never seeds its TLS entropy
- [ ] [ENHANCEMENT][P2] Moved to #252: Harden TCP timeout/retransmit and the close path
- [ ] [FEATURE][P2] Moved to #253: Add IPv6 / dual-stack, multiple addresses per interface, and multi-stack instances
- [ ] [FEATURE][P2] Moved to #254: Validate TLS certificate dates
- [ ] [ENHANCEMENT][P2] Moved to #255: Harden TLS/large-transfer RX-ring backpressure
- [ ] [FEATURE][P2] Moved to #256: Enable guest-to-guest loopback in net-stack
- [ ] [FEATURE][P2] Moved to #257: Give `ata` real device DMA
- [ ] [ENHANCEMENT][P2] Moved to #258: Move the resident pci-bus request loop onto the coroutine/event-loop runtime
- [ ] [FEATURE][P2] Moved to #259: PCI hot-plug
- [ ] [FEATURE][P2] Moved to #260: Support multi-message plain MSI (cap `0x05`)
- [ ] [ENHANCEMENT][P2] Moved to #261: Steer MSI vectors at CPUs other than the BSP
- [ ] [CLEANUP][P2] Moved to #262: Move the kernel notify-type space (0xFF00, 0xFF01) into `abi/opcodes.yaml`
- [ ] [FEATURE][P2] Moved to #263: Define the net owner-push wire protocol with an explicit client `buffer_id`/grant
- [ ] [FEATURE][P2] Moved to #264: Add a multi-interface ifcfg selector
- [ ] [ENHANCEMENT][P2] Moved to #265: Evaluate a packet DMA fast path that removes the RX copy
- [ ] [ENHANCEMENT][P2] Moved to #266: Expand net-stack's lwIP diagnostic `vprintf` and source its clock from a native hook


- [ ] [ENHANCEMENT][P2] Moved to #267: Raise `MEM_ALIGNMENT` to 8 in `lwipopts.h`
- [ ] [CLEANUP][P3] Moved to #362: Use `IP_IFADDR_RECORD_BYTES` in `ip`'s `cmd_show` instead of a hardcoded `24u`

## Graphics, VT, and User Space

Source: `architecture/19-virtual-terminal.md`,
`architecture/20-graphics-framebuffer-and-compositor.md`,
`architecture/23-cli-and-user-space.md`, and
`architecture/24-environment-scopes-and-inheritance.md`.

- [x] [BUG][P2] The desktop vanished from the scanout when the FBTEXT server
  started after the last window had opened
  (Regression: 2026-12-06-fb-start-erases-desktop, `tests/test_virtio_gpu.py`):
  `fbtext_server.c` clears the whole framebuffer and replays the early log
  before it binds `fb`, and the compositor re-locked the overlay on that bind
  but never repainted, so only later damage (the menu bar's clock, the
  pointer) came back and the screendump showed the early log on black (~4% of
  samples lit). A window opened after the bind hid it with its full repaint,
  which made it intermittent; the asynchronous libui (#129) opens gfx_smoke's
  last window before the framebuffer driver starts on CI's x86_64 wasm3 SMP
  runner, so `test_the_scanout_shows_the_desktop` and the mode test failed on
  every run there. The compositor now repaints whole on an `fb` bind while
  vt-0 is visible. Locally the ordering only arises with the framebuffer
  driver delayed by hand (a temporary 25 s wait before its clear: red at 306 of
  10138 samples lit, green at 10001 after the fix); there is no deterministic
  hook that starts it late in a test.
- [x] [BUG][P2] Keys typed before the serial driver started were lost
  (Regression: 2026-11-28-serial-typeahead-lost, `tests/test_serial_typeahead.py`):
  the 16550 driver's init cleared the receive FIFO and the PL011's cleared the
  pending receive interrupt, and the kernel's `console_read` fallback polled
  COM1 itself. The driver now keeps the FIFO, drains the UART before and after
  init, and the kernel never reads COM1. With one CPU under WARP the driver
  starts after the first prompt, so the first command of a session was lost.
- [x] [BUG][P2] The CLI did not park while idle: `cli` and `vt` traded
  `VT_IPC_READ_REQ` / `VT_IPC_RESP` pairs at full dispatch rate with no input
  pending (~770,000 idle wakes in 90 s on `aarch64_warp_single` under HVF). The
  CLI's vt endpoint is watched by two select sets, its reply set and its idle
  set; every send latches both, the reply is drained through the reply set, and
  `ipc_select_wait` then reported the idle set's stale latch as ready on an
  empty endpoint -- and the READ_REQ that wake issued re-armed it. A latch found
  after an empty scan is now re-verified by another scan, never reported as it
  stands (`src/kernel/ipc.c`; `tests/unit/test_ipc.c` S29,
  Regression: 2026-12-04-cli-idle-stale-latch). Stale latches are routine --
  every event loop owns a set, and a second set over the same endpoint latches
  on each message -- and the device manager depended on the spurious wakes: a
  rules load left the PCI descriptor refresh due, which runs only at the top of
  its loop, and the idle path parked untimed over it. Under the strict wait
  every tree stalled after `/user` mounted; the idle path now goes round while
  the refresh is due (`dm_rule_meta_refresh_due`).
- [ ] [BUG][P2] Moved to #268: Typed-ahead console input past about 256 bytes is lost
- [ ] [BUG][P2] Moved to #269: The CLI can lose the ability to resolve ANY command mid-session

- [ ] [BUG][P2] Moved to #270: `gfx-smoke` can page-fault the kernel inside WARP's linear-memory growth

- [x] [FEATURE][P2] Back the VFS root with a real filesystem (a tmpfs), so a mount
  point is a DIRECTORY rather than a reserved top-level name. DONE.

  `fs-manager` holds a mount as an absolute canonical PATH and routes a request to
  the longest such path prefixing it on a whole-segment boundary, so `/` is the
  owner of last resort, `/wfs` does not own `/wfsx`, and `/mnt/usb` outranks
  `/mnt` with no special case. A mount POINT is a directory `fs-manager` creates
  in the filesystem covering it, ancestors included, which retired
  `send_virtual_root_listing`: `ls /` is an ordinary forwarded readdir whose
  entries the root filesystem holds.

  A mount SHADOWS the directory it covers, as on Linux: the mount point is an
  empty directory in the covering filesystem and a path under it reaches the
  mount, so the covered contents are unreachable while the mount stands. That
  keeps mounting a property of the namespace rather than of the covered
  filesystem's state, so a mount cannot fail because someone left a file behind.

  Covered by `tests/unit/test_fs_manager_path.c` (routing, 28 cases),
  `tests/unit/test_fs_manager_backends.c` (mount-path normalization) and
  `tests/test_vfs_root_mount.py` (end to end, filesystem battery). The write side
  is driven by `src/utils/mkdir/`, added because the CLI had no way to create a
  directory at all -- so nothing could demonstrate that `/` was writable rather
  than merely listable.

  REMAINING:
  - `FSMGR_CWD_MAX` is 128 bytes, which bounds the working directory a client can
    hold for EVERY mount -- a path of maximum-length components is unreachable on
    WFS for the same reason. Widen it.
  - DONE: a boot rule carries `ENV{MOUNT}` now, so a filesystem with no backing
    device can be placed by rule. `parse_always_spawn_rule_line` reads it and the
    spawn delivers it as a `mount=` startup argument over the PATH opcode, which
    is the only one that carries arguments. Two instances are placed this way,
    `/home/user` and `/wfs/nested`.
  - The tmpfs `NAME_MAX` is 255 and its names live in the node record, so the
    table costs 50 KiB whether names are long or not. Variable-length names in a
    cell arena would not, at the cost of an allocator with reuse across rename and
    unlink.
  - DONE: mounting at DEPTH and mounting INSIDE another mount are both
    demonstrated, by two rule-placed tmpfs instances that need no disk.
    `/home/user` has its ancestors created as directories in the root filesystem;
    `/wfs/nested` has its mount point created inside the WFS VOLUME, which is the
    other branch of `fsmgr_ensure_mount_points`.
  - DONE: SHADOWING is demonstrated in BOTH directions. `scripts/wfs/nested/covered.txt`
    is in the WFS image, and the tmpfs mounted over `/wfs/nested` hides it --
    verified by a CONTROL run with the mount disabled, where the file is listed,
    so the case measures the mount rather than an absent directory.
    `FSMGR_IPC_UNMOUNT_REQ` removes the mount and the file comes back, which is
    the half that was previously only construction.
  - DONE: mounting is a REQUEST. `FSMGR_IPC_MOUNT_REQ` carries a
    `type=`/`mount=`/`source=` descriptor and has the process manager spawn the
    driver, so placement is one mechanism whether it comes from a boot rule or a
    request. Its reply is DEFERRED because the process manager reads the driver
    module through fs-manager -- see `docs/architecture/18-filesystem-stack.md`.
  - DONE: fs-manager never waits on a backend (`a9ae83565`). Every nested call
    -- forwarding a client request, the backend-info pull, the mount-point MKDIRs
    (`fsmgr_pull_backend`, `fsmgr_backend_mkdir`) -- sends and records a pending
    entry (`fs_manager_pending.{h,c}`), and the client is answered by deferred
    reply when the backend's answer arrives.
  - The backend PROCESS survives its unmount. fs-manager quiesces it
    (`WASMOS_IPC_SHUTDOWN_REQ` with `WASMOS_SHUTDOWN_REASON_UNMOUNT`) and drops
    the table entry, but the driver keeps running and holding a process slot, so
    repeated mount/unmount cycles leak slots. Exiting needs a process-exit path a
    driver can call after answering DONE, which no driver has today.
    (`src/services/fs_manager/fs_manager.c`, the TODO above `handle_unmount_req`.)

- [ ] [TEST][P2] Moved to #271: The overlay-unmap fix (`de9bc5e71e`) has a GUARD, not a demonstration

- [ ] [CLEANUP][P3] Moved to #363: libui returns bare -1 for real failures, so an app can say a UI call failed and not why

- [x] [BUG][P2] fs-manager never released a client's state, so its client table
  grew by one entry per process that ever touched the filesystem, and `umount`
  could not refuse a mount a process was standing in: a working directory left by
  an exited process would have pinned the mount forever. FIXED:
  `WASMOS_IPC_HANGUP` tells a service when a process that sent to it has ended,
  fs-manager releases that context's working directory and fd mappings, released
  slots are reused (`fs_manager_clients.c`), and the working-directory rule is in
  `fsmgr_mount_busy_reason`. A child whose directory the process manager copied
  is covered by `ipc_context_watch` even if it never sends fs-manager anything.
  Pinned by `tests/unit/test_ipc.c` H1-H7, `tests/unit/test_fs_manager_clients.c`
  and `tests/test_vfs_root_mount.py::VfsUnmountTest`.

- [ ] [BUG][P1] Moved to #155: `WASMOS_IPC_HANGUP` reaches private reply endpoints that synchronous waits don't expect

- [x] [BUG][P1] Under wasm3, the ~30th app of a CLI session could not reach
  any service: `date: rtc service not found`, `mount: no filesystem service`.
  FIXED. The cause was a leak in a wasm3 side table, not the endpoint table.
  `wasm_ipc_slot_for_pid` gives each process a "last received message" slot
  on its first receive, from a table of `PROCESS_MAX_COUNT` (64) entries keyed
  by pid. `wasm3_release_pid` never returned it, and pids are never reused, so
  the table filled at the 64th wasm3 process since boot: about 30 at boot plus
  34 `date` runs. From then on, every new app's receive hostcall returned
  `IPC_ERR_NOENT` without consulting any endpoint. The app gave up and exited,
  and the PM's reply then really did hit a missing endpoint. That second NOENT
  is what made it look like endpoint loss. `g_wasm_fs_peer_slots` leaked the
  same way. WARP keeps both tables in hashmaps that `warp_release_pid` already
  prunes. Under GDB at the failure, the chunk chain was intact (9 chunks, all
  links unchanged since boot) and no live endpoint was missing. The earlier
  "cut chain" reading was wrong. Pinned by
  `AppChurnTests::test_more_apps_than_process_slots_all_reach_their_services`
  (72 `date` runs in one session; red at run 34 before the fix).

- [ ] [BUG][P3] Moved to #364: VT/CLI livelock with the VT yield-spinning in `vt_ipc_reply_retry`

- [x] [BUG][P2] fs-manager did not close a dead client's files on their
  backends: it dropped the client's fd mappings, but the backend kept each file
  open for its own lifetime, so a tmpfs (32 open-file slots) refused every open
  once 32 exited processes had left a file open. FIXED: a released client with
  open files keeps its slot (`releasing`) while fs-manager sends their closes
  from a dedicated endpoint, at most `FSMGR_RELEASE_CLOSES_MAX` in flight, and
  the main loop parks on a select set over the service and release endpoints to
  drain the replies. FAT and WFS key open files by the sender's CONTEXT rather
  than its endpoint, which is what lets that close find them. Pinned by
  `tests/unit/test_fs_manager_clients.c` and
  `VfsClientReleaseTest::test_a_dead_clients_files_are_closed_on_their_backend`.

- [x] [BUG][P2] "Hangups are delivered from the reaper, which wakes threads
  mid-dispatch." Investigated and NOT a defect. The reap path runs from the
  process manager's thread, a waiting parent's syscall, or the scheduler AFTER a
  dispatch has released its claim (`process_schedule_once_impl`, "Now that the
  claim is gone"); none holds a scheduler lock, and `sched_wake_thread` is the
  same cross-CPU wake every send performs. Endpoint teardown has always aborted
  waiters from the same place. Pinned by `test_ipc` H8 (a hangup wakes a parked
  receiver).

- [ ] [REFACTOR][P2] Moved to #272: Remove the PROCESS_MAX_COUNT ceiling without giving up slot stability

- [ ] [BUG][P3] Moved to #365: A refused service-class claim gets no reply, so the registering driver blocks forever

VT I/O-multiplexer phase 5 (remaining; phases 0–4 shipped):

- [x] [FEATURE][P2] Route an app's output to its controlling tty instead of straight to
  serial. Every process now has a controlling slot (`process_t.ctty`, set by the
  process manager at spawn: a `wants_tty` shell's own slot, otherwise the
  requester's), and the KERNEL routes by it: the three `console_write`
  implementations (wasm3, WARP, native) call `console_write_tty`, which publishes
  into the vt's console ring as slot-tagged records. Done in the kernel rather
  than in libc as first planned, because Rust/Zig/Go/AS call the host call
  directly and libc would have covered C alone; `wasmos_console_write` therefore
  stays the way user code prints, and is now what its routing says. The missing
  primitive is `serial_owner_write`: registering the ring hands COM1 to the vt,
  which transmits only the serial-bound slot. vt-1's log-mirror rules and
  `VT_IPC_WRITE_REQ` are retired; the kernel log shows on vt-1 only, merged a
  whole line at a time (`vt_outmux`). Verified by
  `tests/test_vt_serial_bind.py` (vt-2's shell output stays off serial while
  vt-1 is bound) and `tests/unit/test_vt_outmux.c`.
- [x] [BUG][P2] A second 16550 UART stalled the boot. Two defects, both fixed.
  The device manager re-armed a PCI/ACPI-matched device whose driver died
  before it was ready with a fresh retry budget after every 8 failures, because
  only a success recorded the device as handled; with one spawn in flight at a
  time, every rule behind it starved and the CLI never came up. A device whose
  retries are spent is now recorded in its rule's `given_up_device_mask` and
  logged ("gave up on <driver>"), and the queue moves on. And `serial` was
  hard-wired to COM1: the instance spawned for COM2 programmed COM1, was refused
  COM1's IRQ, and took the console's "sin" name, so the instance for COM1 died.
  The device manager now passes an ACPI-matched driver its `io=`/`irq=` as spawn
  args (the values its grant is built from), `serial` serves that UART, and only
  the instance on COM1 registers "sin" and the kernel console hook; another
  registers a name derived from its base ("s2f8"). The shipped rule still binds
  COM1 only, because COM2 carries the kernel log under `log.serial=com2`. Pinned
  by `test_device_manager_block_rules` (a driver that never comes up does not
  starve the queue) and `tests/test_serial_second_uart.py` (both UARTs served,
  console input intact).
- [ ] [CLEANUP][P2] Moved to #273: Convert the bare `-1`s left in the files the console-routing change touched
- [ ] [CLEANUP][P3] Moved to #366: Delete `console_ring_t` and the plumbing that fills it now that nothing drains it
- [ ] [ENHANCEMENT][P3] Moved to #367: Rotate `/var/log/messages` instead of truncating it
- [ ] [FEATURE][P3] Moved to #368: Keep the system log across reboots
- [ ] [ENHANCEMENT][P3] Moved to #369: Move the console slot's shell out of `sysinit.rc` too, so the vt owns every shell

Other graphics/VT/UI:

- [x] [BUG][P1] Reclaim old libui font buffers when text buffers grow, and the
  compositor's title-glyph buffers on growth. DONE with the transfer-buffer
  migration: `ui_font_ensure_buffer` and the compositor's `ensure_font_buffer`
  both release the previous buffer before publishing the new one, and the
  release cascade-revokes its borrow, so neither an id nor a grant is stranded.
- [ ] [ENHANCEMENT][P2] Moved to #274: Make `libui`, font-service, and compositor allocation/index arithmetic overflow-safe
- [x] [FEATURE][P2] Add an explicit mode-set / update-framebuffer-info path for runtime
  mode changes. Done: after its adapter accepts a mode the framebuffer driver
  reports it through the native API's `framebuffer_set_geometry`
  (`framebuffer_set_geometry`, `src/kernel/framebuffer.c`; only the registered
  framebuffer driver may), so the compositor, which remaps from the kernel's
  framebuffer info, follows the change (`tests/test_ramfb_mode.py`).
- [ ] [ENHANCEMENT][P2] Moved to #275: Make VT cell/reply/replay writes robust under framebuffer backpressure
- [ ] [BUG][P1] Moved to #156: Rapid TTY switching duplicates or misaligns the prompt
- [ ] [FEATURE][P2] Moved to #276: Add a real WASM link step to the AssemblyScript `libui` build
- [ ] [ENHANCEMENT][P2] Moved to #277: Script engine: diagnose unclosed `if` blocks and keep `script`/`source` scope semantics
- [ ] [FEATURE][P2] Moved to #278: Expand VT behavior only from an explicit compatibility need


- [ ] [BUG][P1] Moved to #157: Type-check `ui_component_set_text`
- [ ] [BUG][P1] Moved to #158: Destroy an open popup's compositor window at teardown
- [ ] [BUG][P3] Moved to #370: Add the '9' glyph to the AssemblyScript libui `drawDigit3x5`
- [ ] [CLEANUP][P3] Moved to #371: Remove a no-op self-assignment in `libui_dropdown`
- [x] [BUG][P1] Flush after the tetris back-buffer blit under wasm3, or gate the
  app on WARP. MOOT. Tetris presents into a transfer buffer it owns, and
  `xfer_buffer_map` places that buffer's own frames in linear memory on BOTH
  runtimes (`tests/test_xfer_map_alias.py`), so the blit reaches the compositor
  with no write-back call on either. The runtime-specific hazard was the shmem
  overlay's, and it went with it.


- [ ] [BUG][P1] Moved to #159: Apply the scroll offset when hit-testing scroll-view children
- [ ] [BUG][P1] Moved to #160: Type-check `ui_component_text_len`
- [ ] [BUG][P1] Moved to #161: Make "no selection" representable
- [ ] [BUG][P1] Moved to #162: Reopen a menu popup when its entries change without changing the child count
- [ ] [ENHANCEMENT][P2] Moved to #279: Split `ui_component_list_append`'s return

- [x] [BUG][P1] WARP's `xfer_buffer_read` and `xfer_buffer_write` host calls
  check `offset + len` in 32 bits (`src/kernel/warp/link.cpp`), so a guest
  passing offset -1 (0xFFFFFFFF) wraps past the bound and the kernel copies
  from, or writes to, kernel memory ~4 GiB beyond the buffer. wasm3 refuses a
  negative offset. Fix with a 64-bit range check shared with wasm3's semantics
  (as `block_buffer_check_range` does for block buffers) and a red-first
  regression test from a WARP guest; tracked as its own PR. `virtio_gpu`
  refuses negative offsets itself meanwhile. Fixed: both runtimes bound the copy with
  `xfer_buffer_check_copy_range` (i32 arguments as passed, 64-bit sum), so
  offset -1 is `xfer_buffer.RANGE` on WARP as on wasm3. `xfer_map_alias`
  reads and writes at offset -1 (`tests/test_xfer_map_alias.py`); before the
  fix the read took a kernel translation fault on aarch64 WARP. Host cases in
  `test_xfer_buffer_object`. Regression: 2026-11-29-warp-xfer-offset-wrap.
- [x] [ENHANCEMENT][P2] Buffer libc's stdio streams. A `FILE` was unbuffered:
  every `fread` is an `xfer_buffer` acquire, grant and release plus a synchronous
  FS round trip, and every `fseek` another. Doom's `R_Init` reads each texture and
  sprite lump with a seek and a read, thousands of them, and takes ~130 s under
  HVF before the first frame (`tests/test_doom.py` waits 600 s for it). A per-
  stream read buffer, with `fseek` inside it moving only the position, would turn
  runs of adjacent lumps into one read each; `fgetc`/`fscanf` would stop costing
  a round trip per byte. Done: `src/libc/src/stream.c` keeps a 64 KiB buffer per
  file stream, a seek inside it moves only the position, and `exit()` flushes
  pending writes; `tests/unit/test_libc_stream.c` counts the read/write/lseek
  calls. `tests/test_doom.py` (boot, first frame, 35 frames, keys) now passes in
  25 s under HVF.
- [ ] [BUG][P2] Moved to #280: Doom's F2 (save), F3 (load) and F4 (volume) never arrive
- [ ] [ENHANCEMENT][P3] Moved to #372: Doom does not survive a compositor restart
- [x] [BUG][P1] Quitting Doom trapped before anything was saved. `D_DoomMain`
  registers `I_AtExit((atexit_func_t) G_CheckDemoStatus, true)`
  (`libs/doomgeneric/doomgeneric/d_main.c`), a `boolean (void)` called through a
  `void (*)(void)`; wasm's `call_indirect` checks the signature, so `I_Quit`
  trapped. Fixed in the port: it links with `-Wl,--wrap=I_AtExit` and registers
  a correctly typed adapter instead, and sets `show_endoom = 0` (the ENDOOM exit
  function ends in `exit(0)` before the window teardown). `tests/test_doom.py`
  `test_d` quits twice. Regression: 2026-12-03-doom-quit-trap.
- [ ] [ENHANCEMENT][P3] Moved to #373: Doom's engine settings (volume, screen size, gamma, messages) never persist
- [ ] [ENHANCEMENT][P3] Moved to #374: Doom's fullscreen window sits below the topmost menu bar
- [ ] [ENHANCEMENT][P3] Moved to #375: Leaving Doom's fullscreen centres the window instead of restoring where it was
- [ ] [TEST][P2] Moved to #281: Run `tests/test_doom.py` under wasm3
- [ ] [TEST][P2] Moved to #282: Check the other languages' allocators against a non-contiguous `memory.grow`

## arm64 Port

The aarch64 port targets QEMU `virt` (GICv3 + ITS, PCIe ECAM, virtio) under
HVF on Apple Silicon or TCG; bare-metal Apple Silicon is out of scope. It boots
to the CLI under wasm3 or WARP on one core or, with `WASMOS_SMP`, on several
started through PSCI `CPU_ON`, with console input through the PL011 driver, and
passes `run-qemu-test`. Every QEMU battery runs on it in CI (`aarch64_wasm3_smp`
and `aarch64_warp_smp` in `tests/batteries.json`); a test whose subject aarch64
lacks is skipped there with `requires_arch` (`scripts/qemu_test_framework.py`),
and the reason it prints names what is missing. Read
`docs/architecture/38-aarch64-platform.md` first, then `04-boot-and-handoff.md`,
`06-memory-management.md` and `10-capability-and-policy.md`.

- [x] [BUG][P1] An EL0 exception other than an instruction or data abort panics
  the kernel on aarch64: `aarch64_exception` (`src/kernel/arch/aarch64/cpu_aarch64.c`)
  contains only aborts the memory service cannot resolve, and sends an
  undefined instruction, `BRK`, an alignment fault or any other EL0 sync
  exception to `kpanic`. A user process can therefore bring the system down.
  x86_64 terminates the process for every CPL3 exception type; aarch64 should
  do the same for every exception taken from EL0 (`VECTOR_EL0_SYNC`), with a
  ring-3 fault test that raises each class from EL0. Fixed: `aarch64_exception`
  ends the process (`terminate_el0`, exit -11, `PROC_EXIT_REASON_FAULTED`) for
  every EL0 sync exception the syscall path and the memory service do not
  consume. `debug.el0_fault_test=all` spawns raw-code EL0 probes for an
  undefined instruction, `BRK` and a misaligned PC
  (`tests/test_el0_faults.py`, boot-and-init; red before the fix: the `udf`
  probe panicked the kernel). An unaligned exclusive load is not probed:
  neither TCG nor HVF raises its alignment fault. Regression:
  2026-11-29-aarch64-el0-sync-panic.
- [x] [BUG][P2] Every SError panicked the kernel on aarch64, including a
  a corrected error (AET=CE), which the RAS syndrome reports so the PE can
  continue. It is now logged and the interrupted context resumes; every other
  SError stays fatal, UEO included, since there is no memory-failure handling
  to contain a poisoned location when it is consumed
  (`aarch64_serror_classify`, `src/kernel/arch/aarch64/serror_aarch64.c`;
  `tests/unit/test_serror_aarch64.c`, Regression: 2026-12-04-serror-ce-panics).
  Found by the PR #107 review.
- [ ] [FEATURE][P2] Moved to #283: aarch64: end only the offending process on an uncorrected SError from EL0
- [ ] [FEATURE][P3] Moved to #376: virtio-tablet (absolute pointer)
- [ ] [BUG][P3] Moved to #377: Input drivers drop a notify a full subscriber queue refuses, leaving keys held
- [ ] [TEST][P3] Moved to #378: `tests/test_virtio_input.py` checks the keyboard end to end but not mouse motion
- [ ] [TEST][P3] Moved to #379: CI builds only the PL031 clock; `WASMOS_RTC_EFI` is verified locally only
- [ ] [FEATURE][P3] Moved to #380: The firmware clock reports the firmware's wall time unconverted
- [x] [FEATURE][P2] Runtime mode setting through virtio-gpu. An FBTEXT server
  with a presenter but no adapter backend offers the listed modes and asks the
  presenter (`DISPLAY_IPC_SET_MODE_REQ`, descriptor in its own buffer),
  answering SET_RESOLUTION once the presenter has; `virtio_gpu` swaps scanout 0
  onto a resource at the new geometry over the same pages. The loader reserves
  the blit-only scanout for the largest listed mode. `test_virtio_gpu`
  (`VirtioGpuModeTest`) covers modes below and above the boot mode on both
  machines; `test_vt_mode_regrid` runs on aarch64's virtio GPU.
- [ ] [FEATURE][P2] Moved to #284: virtio-gpu 3D (VIRGL / venus contexts)
- [x] [TEST][P2] The storage tests run on aarch64. Where there is no IDE the
  harness attaches the ESP, the `/user` image and the WFS image as virtio-blk
  at pinned slots (`BOOT_/USER_/WFS_VIRTIO_BLK_ADDR`), and `storage_layout()`
  names the harness's disks per architecture (ATA on x86_64, virtio-blk on
  aarch64, the same shape on both). Tests name disks through it, and a test's
  own disk by the slot it pins, never as "the" virtio disk. `/wfs` mounts on
  aarch64 unchanged, since its rule matches the volume's uuid.
  `test_ata_restart` stays x86_64-only: QEMU `virt` has no IDE.
- [x] [FEATURE][P2] PCI INTx on aarch64. A read of a function's Interrupt Line
  register that finds it unknown (0xFF) routes the pin first, as x86 firmware
  would have: swizzled through every bridge above the function to the host
  bridge, whose INTA..INTD are `virt`'s SPIs 3..6, and the INTID written back
  (`pci_cfg_aarch64.c`, `pci_intx.h`). The virtio drivers route any line but
  `WASMOS_PCI_IRQ_NOT_ROUTED` rather than only ISA lines below 16.
  `VirtioBlkIntxFallbackTest` runs on aarch64. The wiring is `virt`'s; the
  `_PRT` belongs to the firmware-tables entry below.
- [x] [FEATURE][P2] The aarch64 platform comes from the firmware's ACPI tables:
  the GIC distributor, redistributor range and ITS from the MADT
  (`acpi_tables_aarch64.c`, brought up in `irq_late_init`), the PSCI conduit
  from the FADT's ARM boot flags, and the console UART from the SPCR, which the
  loader reads and passes in `boot_info` (version 8) so the kernel's first byte
  goes to it (`tests/test_aarch64_firmware_discovery.py`,
  `tests/unit/test_acpi_tables_aarch64.c`).
- [ ] [FEATURE][P2] Moved to #285: aarch64: route PCI INTx from the host bridge's ACPI `_PRT`
- [ ] [ENHANCEMENT][P3] Moved to #381: Map aarch64 platform devices above the direct map's device GiB
- [x] [FEATURE][P2] The aarch64-only items of the weak-memory audit: a new
  page table is ordered (`dmb ishst`) before the descriptor that publishes it
  and a new root before it can reach a TTBR; the klog ring is registered with a
  release on `phys` read with acquire, and its doorbell set with release and
  taken with an exchange; `started` and kpanic's `captured` are read with
  acquire; the console ring's `write_pos` is a release store. None of these is
  reproducible on demand -- each needs a table walk or a store reordering no
  test can force -- so none has a red-first test. Validated under
  `-accel hvf -smp 4` (real Apple cores, weak ordering): the stress gate 15/15
  and the full aarch64 suite (337 tests).
- [x] [FEATURE][P3] Stop a CPU that spins with IRQs masked on aarch64: on a GIC
  with one security state the stop SGI is Group 0, taken as an FIQ, and FIQs
  stay unmasked in the kernel (`tests/test_kpanic_stop.py`).
- [ ] [FEATURE][P3] Moved to #382: aarch64: stop a CPU spinning with IRQs masked on a GIC with two security states
- [x] [ENHANCEMENT][P2] Per-root ASIDs, so a root switch keeps the other roots'
  TLB entries. DONE: 8-bit ASIDs carried in the root value (TTBR0 format),
  every TTBR0 leaf non-global, ASID reuse after a full invalidation, a shared
  overflow ASID flushed on switch-in (`debug.asid_test=1`,
  `tests/test_tlb_shootdown.py`).
- [ ] [ENHANCEMENT][P3] Moved to #383: aarch64 kernel exception frames
- [x] [FEATURE][P2] WARP aarch64 backend in the kernel (ring-3 trampolines and
  `ERET` entry, `warp_jmp`, guest atomics, stack fence); every QEMU battery runs
  on `aarch64_warp_smp`.
- [x] [FEATURE][P2] Per-arch WARP AOT artifacts in packaging: `warp_aot`
  compiles for the tree's architecture and aarch64 WARP trees load AOT
  (`tests/test_warp_aot.py`).
- [x] [FEATURE][P2] Fat packages: `.wap` v12 tags each AOT binary with its ELF
  machine and may carry one per architecture; the kernel uses only its own
  and otherwise compiles the bytecode. `examples/` demo apps ship fat
  (`aot = "all"`).
- [x] [FEATURE][P1] Keyring service (`src/services/keyring`): reads the PEM
  public keys in `/boot/system/keys/` and registers the Ed25519 ones with the
  kernel (`keyring_register_key`, `keyring.register`), which then verifies a
  package signed by one to the publisher trust level. The build's app key signs
  the `examples/` apps that ask only for app kinds (`tests/test_keyring.py`).
- [x] [FEATURE][P1] RSA-PSS package signatures (algorithm 2 of the signature
  record): the packer signs with a host mbedTLS subset (`--sign-rsa`), the
  keyring registers RSA keys of 2048 to 4096 bits, and the kernel verifies with
  its own mbedTLS subset (`test_wasmos_app_rsa`, `tests/test_keyring.py`,
  `tests/test_signed_packages.py`).
- [x] [FEATURE][P1] "Start anyway" for a signed package that fails
  verification, as macOS and Windows offer: `trust allow <app.wap>` allows the
  package's SHA-512 digest (kernel allowlist, `/boot/system/keys/allow.lst`),
  `trust add-key <key.pem>` adds a publisher's key; both need `keyring.admin`,
  which the console shell holds. An allowed package starts from bytecode with
  `ipc.basic` (`test_wasmos_app_allow`, `tests/test_trust.py`). `trust list`,
  `trust disallow` and `trust remove-key` show and withdraw both.
- [ ] [TEST][P3] Moved to #384: Trust withdrawals (`trust remove-key`/`disallow`) are verified inside the guest only
- [x] [ENHANCEMENT][P3] An AOT binary rebinds imports by position in the
  host-call table and recorded no table identity, so a package compiled
  against an older table bound the wrong functions on a newer kernel. `.wap`
  v13 records `WASMOS_HOSTCALL_ABI_TAG` (generated hash of the AOT table) per
  AOT binary; a binary naming another table runs from its bytecode
  (`WASMOS_APP_AOT_STALE_ABI`; `test_wasmos_app_aot`, `test_warp_aot`
  `aotstale`).
- [x] [BUG][P2] A package importing a host call its runtime does not provide
  was admitted and started; the guest trapped only on reaching the call, and
  the spawner saw a process die with a bare -1. Spawn admission now refuses it
  (`proc_spawn.UNKNOWN_HOSTCALL`, the import named in the kernel log, a CLI
  reason; `test_wasm_imports`, `test_unknown_hostcall`).
- [x] [BUG][P1] A WARP ring-3 guest resumed after a preemption took its next
  trap or host call at the top of its thread's kernel stack, 4 KiB (the red
  zone) above the kernel frames that made the ring-3 call; a host-call chain
  deeper than that overwrote them, and `pm_app_entry` resumed with garbage
  locals (`aarch64_unhandled_exception` in `wasmos_app_stop` or
  `process_set_exit`, `aarch64_warp_smp` boot-and-init, `test_supervisor`).
  The ring-3 entry stack pointer is now per thread
  (`thread_t.warp_r3_entry_sp`) and the dispatch publishes it.
  Regression: 2026-11-29-warp-r3-entry-stack. No host test reaches it (it
  needs a preemption in ring 3 and a real trap path); evidence is QEMU under
  TCG, `test_supervisor` on `aarch64_warp_smp`: 4/4 runs panicked without the
  fix, 4/4 passed with it, and 2/2 passed with only the red zone raised to
  64 KiB.
- [x] [BUG][P2] A single-CPU WARP system never echoed the first CLI command
  after boot (`aarch64_warp_single`, `run-qemu-test`'s `halt`): the keys were
  typed while no serial driver held COM1 yet and were lost, not a WARP
  scheduling stall. Fixed by the serial type-ahead change (#100,
  Regression: 2026-11-28-serial-typeahead-lost).
- [ ] [FEATURE][P3] Moved to #385: Cache maintenance for DMA on non-coherent aarch64 platforms
- [x] [TEST][P2] The ring-3 suite runs on aarch64 (`run-qemu-ring3-test`): an
  A64 IPC smoke process making the same syscalls as x86_64's, and seven fault
  probes under x86_64's names -- a kernel-half read, write, exec, undefined
  instruction, privileged DAIF write, BRK, misaligned PC
  (`arch/aarch64/ring3_probes_aarch64.S`) -- with reason markers from
  `terminate_el0`. #DE, #DB, #OF, #NM and #SS have no aarch64 counterpart and
  are not spawned; the fault policy no longer waits for a probe it was never
  given. The smoke process found `IPC_CALL` reading its message type as 0 on
  aarch64 (the secondary-return register x1 is argument 1 there), fixed with
  `test_syscall_ipc_aarch64`, Regression: 2026-12-05-aarch64-ipc-call-type-zero.
  The battery axis and CI runner already exist.

## Validation and Documentation

Source: `architecture/25-diagnostics-status.md`,
`architecture/26-repo-map-and-validation.md`, and
`architecture/27-python-test-framework.md`.

- [ ] [TEST][P2] Add behavioral regression coverage with every new subsystem contract;
  reject source-text assertions.
- [ ] [CLEANUP][P2] Moved to #286: Reconcile the diverged duplicate `mutex.h` and `rtc_ipc.h` headers in libc and libsys
- [ ] [BUG][P2] Moved to #287: Host unit tests do not rebuild when an `-iquote` or relative-include header changes
- [x] [BUG][P2] Find why a `date` request to the rtc goes unanswered on WARP SMP
  (`test_app_churn`: "run N: date produced no result"). Root cause: the
  AssemblyScript `EventLoop.rearmMessage()` settled the message future from the
  deferred ring at once, copying the next message into the `messageRecord` the
  awaited value still pointed at. With two requests dispatched in one pump turn
  (`POLL_BUDGET` 8), a driver that re-arms before reading (rtc, keyboard, mouse,
  serial) served the second request twice and dropped the first. Re-arming now
  leaves the future unarmed until the next `nextMessage()`
  (Regression: 2026-11-27-rearm-overwrites-message in
  `tests/unit/test_as_eventloop.ts`). The same stall cascaded into 14 "never
  echoed" CLI failures on main (run 45886701973, boot-and-init x86_64_warp_smp).
  The investigation notes follow. Not a supervisor
  regression: it reproduces on `f35dc70c`, before the supervisor merge (1 in 7
  runs), as on `df536c7e` (1 in 15). Not WARP-only either: wasm3_smp batteries
  hit it twice in four runs on the supervisor branches (`2ca66919` run 58, the
  F3 branch run 70), each time with the same signature, and it passed 12/12
  alone afterwards. Idle it is rare (0 in 20 on WARP); saturating the
  host CPU with busy loops while looping the test is the reproducer. Both stall
  dumps agree: `date` got its `SVC_IPC_LOOKUP_RESP`, sent `RTC_IPC_READ_REQ`
  (`req=2`), and waits on its reply endpoint with nothing queued; the request
  sits ~29 slots back in the rtc endpoint's ring (the dump's `sent ->` scans
  the ring, so it was enqueued and since consumed), and the rtc is idle in
  `ipc_select_wait` having served ~29 later `RTC_IPC_READ_REQ`s from
  `menu_bar`. So the loss is between the rtc's AssemblyScript event loop
  dequeuing the request (`ipc_drain` + `IpcMessage.readLast`) and its reply
  `ipc_send`, whose result `serveRequest` ignores. Suspects: the per-pid
  last-message slot read by `ipc_last_field` racing on SMP, and the loop's
  intent match by request id alone (`date` always uses `req=2`).
- [ ] [FEATURE][P2] Moved to #288: Finish the toolchain SDK's remaining Stage 1 milestones
- [ ] [ENHANCEMENT][P3] Moved to #386: Guest builds are not reproducible across hosts
- [ ] [ENHANCEMENT][P3] Moved to #387: Decide whether to relax or drop the 32 KiB Zig layout budget
- [ ] [BUG][P2] Moved to #289: `wasmos-rustc`/`-zig`/`-tinygo` silently drop `-l`/`-L`/`.a` arguments
- [ ] [TEST][P3] Moved to #388: Run the SDK's *compilers* on Linux
- [ ] [TEST][P2] Moved to #290: Give the host suite a way to test wasm32-only libc behaviour
- [ ] [TEST][P2] Moved to #291: Cover `fread`/`fwrite`
- [ ] [TEST][P2] Moved to #292: Add stress/negative tests for shootdown, restart, cancellation, link-down and DMA paths
- [ ] [TEST][P2] Moved to #293: Add graphical input-injection tests on virtio-serial
- [ ] [ENHANCEMENT][P2] Moved to #294: Make `scripts/quality.sh` clang-tidy lint C++ sources
- [ ] [DOCS][P2] Keep architecture documents authoritative for design, `STATUS.md` concise
  for current behavior, and this file limited to unfinished work.


- [ ] [TEST][P2] Moved to #295: Restore coverage for cases whose assertions no longer reach the documented scenario
- [ ] [TEST][P2] Moved to #296: Align `stubs_native_libsys.c`'s `str_copy_bytes` with the real one
- [ ] [TEST][P2] Moved to #297: Correct the `user_mutex_user_try_lock`/`_unlock` stub arity
- [ ] [TEST][P2] Moved to #298: Wire up or delete `tests/unit/include/spinlock.h`
- [ ] [TEST][P2] Moved to #299: Make the threading selftest's join markers reflect what they name


- [ ] [TEST][P2] Moved to #300: Make `stubs_xfer_buffer_platform.c`'s `pfa_free_pages` model the real allocator
- [ ] [TEST][P2] Moved to #301: Distinguish the `_noirq` spinlock forms in `stubs_spinlock.c`
- [ ] [TEST][P2] Moved to #302: Close the gaps in `tests/unit/include/sched_event.h`
- [ ] [TEST][P2] Moved to #303: Make `test_hostcall_ipc.cpp`'s timed-select rows actually reach a deadline

- [ ] [TEST][P2] Moved to #304: Make `run-qemu-sched-stress-test` spread across CPUs, or stop claiming it does

- [ ] [BUG][P1] Moved to #163: Confirm the SMP scheduler stress panic stays fixed

- [ ] [BUG][P0] Moved to #164: Guest reaches no CLI prompt in CI: whole-session stall (remaining face: QEMU crash)
- [ ] [BUG][P1] Moved to #165: `test_virtio_net_notify_e2e` RX-frame-notify case fails about 1 run in 5

- [ ] [BUG][P0] Moved to #166: Confirm the whole-session wedge stays fixed

- [x] [BUG][P1] `test_shmem_grant_revoke_pair` fails intermittently in the
  `scheduler-and-ipc` battery. OBSOLETE: the test and the apps it drove were
  deleted with the shmem subsystem, so the flake has no subject. Worth keeping
  the finding it produced, because it outlived its test: the failure was NOT the
  whole-session wedge. The 2026-08-16 thread dump showed no endpoint had refused
  a send (the wedge's signature) and cli was RUNNING rather than stranded, with
  the marker missing at the early-boot stage. Whatever it was, it is its own
  fault and still uncaptured.

- [ ] [DOCS][P3] Moved to #389: Correct the commit messages in `fdd4472ef6..1c6bc236ec` that name WARP twice

- [ ] [ENHANCEMENT][P2] Moved to #305: Make the build configuration say what it is, or refuse

- [ ] [TEST][P1] Moved to #167: Give the host unit gate a per-test timeout

- [ ] [TEST][P2] Moved to #306: Investigate the `ps tree` flake under the 64-test CLI suite
