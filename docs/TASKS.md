# Active Tasks

This file is the agent-facing work index: it lists unfinished, actionable work
by subsystem. It is not a changelog and does not repeat completed baseline
work. See `STATUS.md` for the current implementation snapshot, `git log` for
history, and `ARCHITECTURE.md` for the complete document map.

## How to Use This File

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
- [ ] [BUG][P2] WARP's `framebuffer_map` remaps the framebuffer's frames into
  the linear-memory slot (`paging_map_4k` on the slot alias) and records
  nothing, so the slot decommit at reap passes the framebuffer's frames to
  `pfa_free_pages`, which inserts frames above the tracked range straight into
  the free pool; the slot frames it replaced leak. Found by reading the code
  while making `phys_map` a mapping (which unmaps its windows before the
  decommit); not reproduced, since the compositor never exits in the suite.
- [ ] [GAP][P3] `phys_map` windows are writable. wasm3 could map them
  read-only, but WARP's ring-3 republish (`warp_mem_ring3_map_linmem`) maps
  every committed linear-memory page read-write, so a read-only overlay needs
  per-window attributes there first. Until then an `mmio.map` holder can write
  firmware ACPI memory, NVS included.
- [ ] [BUG][P2] An x86_64 guest with more than about 512 MiB of RAM panics at
  boot: with `-m 2G` the kernel takes a #PF at `0x7db23000` in `memcpy` from
  `kernel_boot_build_bootinfo_shadow`, reading boot data the firmware placed
  outside the 512 MiB higher-half window (`KERNEL_HIGHER_HALF_WINDOW_BYTES`).
  The harness boots 512 MiB, so no suite sees it.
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
- [ ] [BUG][P2] The process manager is classified as a poller although it
  blocks, so work stealing never moves it off a busy CPU. It returns
  `PROCESS_RUN_YIELDED` after every handled request and after waking from
  `ipc_select_wait` (`process_manager.cpp`, the empty-queue path), and every
  `PROCESS_RUN_YIELDED` sets `sched_sticky` (`process.c`), which
  `cpu_sched_steal_pick` skips. `PROCESS_RUN_YIELDED` means both "polled and
  found nothing" and "blocked, woke, did work"; only the first is a poller to
  keep home. The anti-starvation slot (`SCHED_ANTISTARVATION_STREAK`) does not
  cover it either: it is granted at dispatch, and a CPU whose current thread
  never gives up the CPU never dispatches. Seen only under heavy host
  contention (x86_64 TCG `-smp 4` on a macOS host also running four stray
  QEMU guests and a second TCG session): `tests/test_timer_tick.py` stalled
  before the prompt with the process manager `st=ready rq=1` on the queue of
  the CPU fs-wfs held while the other CPUs ran their idle threads (the next
  entry is what held it). On an unloaded host the same test passes 6 of 6
  (branch and main `b208204aa`), so this is a latent starvation path that host
  load exposes, not a reproducible failure; a test for it has to slow the
  holder deliberately.
- [ ] [BUG][P2] fs-wfs drives each file operation in a busy wait.
  `wfs_ops_run` (`src/drivers/fs/wfs/wfs_ops.c`) starts the operation's
  coroutine, then loops -- 32 coroutine steps, a `wasmos_sys_event_loop_poll`
  with an 8 ms timeout, repeat -- until the task is dead, instead of returning
  to the driver's event loop and resuming the request when its completion
  arrives. While an operation is outstanding fs-wfs wakes at least every 8 ms
  whether or not anything completed, and serves no other request. In the
  contended stall above, fs-wfs was `st=running` with climbing ticks and
  `disp=0`, saved PC `process_trampoline` (one dispatch, never redispatched;
  the last line was `[warp-driver] start: fs-wfs`): consistent with this loop
  during mount, not confirmed. Needed: the request path suspends on the coroutine/future
  runtime and the event loop resumes it, with no drive-until-done wrapper.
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
- [ ] [FEATURE][P2] Add `xfer_buffer_map_borrow`: a rights-checked, borrow-scoped
  CPU mapping, so a BORROWER can reach a buffer zero-copy. Today the matrix has a
  hole. Owner + CPU is `xfer_buffer_map`; borrower + device is `dma_map_borrow`,
  which returns a device DMA address; borrower + CPU has no zero-copy path at all
  and must use `xfer_buffer_read`/`write`. The distinction the ABI actually draws
  is not owner-vs-borrower but WHO TOUCHES THE PAGES -- a device or a guest CPU --
  and the CPU half of the borrow side is simply missing.

  The hole binds precisely because ownership is fixed by contract: the client owns
  and the server is a grantee (`12-dma-transfers.md`), so any server that must
  READ a client's bytes with the CPU rather than a device is forced onto a copy.
  A compositor reading an app's surface to blend it is the case that makes this
  worth closing; the FS and block paths avoid it only because they DMA.

  Model it on `dma_map_borrow`, which already establishes borrow-scoped mapping
  with rights validation (`flags` must be non-zero and a subset of the borrow's
  rights): take a `borrow_id`, validate the requested access against the borrow,
  return a linmem byte offset like `xfer_buffer_map` does, idempotent per borrow,
  with an unmap that tears the window down.

  Constraints established 2026-08-29, all load-bearing:
  - WRITE implies a readable mapping. x86-64 PTEs encode permission as presence
    plus a single R/W bit (`paging.c:683-690` translates MEM_REGION_FLAG_WRITE to
    PT_FLAG_WRITE, MEM_REGION_FLAG_READ is not consulted at all), so write-only is
    not representable. Say so in the ABI doc rather than implying an enforcement
    the MMU cannot deliver. WRITE alone stays meaningful for `dma_map_borrow` and
    the copy calls, where direction is enforced by the device or by the call.
  - The mapping necessarily sets MEM_REGION_FLAG_USER, so the guard at
    `paging.c:651` on USER && WRITE is where the existing safety reasoning about
    writable user mappings lives; read it before adding a second caller.
  - Teardown ordering: the window must not outlive the borrow. `unborrow` and
    `reborrow` already exist, so revocation has to tear the mapping down rather
    than leave stale PTEs over frames the owner may release.
  - No new disclosure: the frames are already readable by any acquirer via the
    owner map, and a borrower is someone the owner chose to hand the buffer to.
    See the zero-on-acquire item below, which is the pre-existing gap and is
    independent of this one.

  Unblocks the compositor compositing from a borrowed surface without a copy,
  which is the shape the graphics migration wants: a draw list by default via
  `GFX_IPC_SUBMIT_COMMANDS` (0x0204, allocated and "not yet dispatched" --
  `docs/architecture/20-graphics-framebuffer-and-compositor.md:131`), and an
  app-owned surface borrowed to the compositor when an app must author pixels
  itself.

  The draw list itself goes in a CLIENT-OWNED DESCRIPTOR, never in the four IPC
  argument words: `arg0 = buffer_id, arg1 = offset, arg2 = size`, per the rule in
  `AGENTS.md` and `skills/wasmos-add-opcode` §"Step 0". A command list is
  unbounded and grows by construction, which is exactly what the four words are
  not for. The app acquires the descriptor buffer once and reuses it, so the
  per-frame cost is one write into an already-mapped buffer.

  Moving the primitives compositor-side also retires four separate rasterizers --
  `vt_main.c` (35 fill/blit sites), `tetris.rs` (20), `libui.ts` (12),
  `gfx_smoke.c` (2) -- into the one service that owns the pixels.

  TEXT IS THE CASE THAT PAYS BEST. With a text command in the list, NO app needs
  font rendering at all: the compositor resolves it through `font_service`, which
  already exposes `handle_raster_glyph` and `handle_raster_text_into`. Today an
  app that wants text either talks to font_service itself -- acquiring the text
  and mask buffers itself -- or hand-rolls a bitmap font, as `libui.ts` does with its built-in 3x5 digit
  font (`drawDigit3x5`, digits 0-8 only). Both disappear.

  That also settles what the app-owned pixel surface is FOR. Rendering pixels
  yourself stops being the default path every app walks and becomes an ACTIVE
  CHOICE, taken by the apps that genuinely author pixels -- an image viewer, a
  game, a terminal's scrollback blit. Everything else -- chrome, widgets, labels,
  menus -- submits commands and never acquires a surface, never borrows one to
  the compositor. It is also the natural
  virtio-gpu seam: a draw list is already the shape a GPU consumes, so forwarding
  becomes a backend swap behind `SUBMIT_COMMANDS` rather than an ABI change.
- [ ] [BUG][P2] `xfer_buffer_acquire` hands out frames without zeroing them, so a
  fresh buffer can carry a previous tenant's bytes: another process's released
  buffer, a dead app's window contents, a previous FS response. The path is
  `xfer_buffer_acquire` -> `object_alloc_backing` -> `pfa_alloc_pages`, and there
  is no `memset` in `src/kernel/xfer_buffer/xfer_buffer.c` or in the frame
  allocator. Acquiring is not capability-gated (`warp_buffer_acquire` checks kind,
  size, context and `warp_buffer_role_allowed`, no DMA capability), so any process
  that may hold buffers can acquire one, map it as owner and read the recycled
  contents before writing.

  Fix is one `memset` over the freshly allocated frames in `object_alloc_backing`
  -- once at acquire, not per borrow or per map, so it costs nothing on the
  read/write/borrow paths. The value is that "a fresh buffer is empty" becomes a
  property callers may rely on.

  Graphics surfaces are the largest recycled frames in the system, so a freed
  3 MB window handed to the next app is this issue at its worst size.

  Tagged P2 because it is deliberately deferred, not because the consequence is
  small -- by this file's own tag rules a silently-unenforced isolation property is
  P1. Re-tag if guest isolation becomes a near-term goal.
- [ ] [FEATURE][P2] Move native `.wap` services from ring 0 to the ring-3 native execution
  path (syscall-backed `libsys_native` primitives + capability enforcement).
  Unblocks isolating `gfx-compositor`, `font-service`, and `net-stack`
  (`architecture/11`:380-414).
- [ ] [FEATURE][P2] Run the **wasm3 interpreter at CPL=3** via a ring-3 trampoline, reusing the
  WARP scaffolding. Depends on the native ring-3 execution path above.

  Two payoffs, the second bigger than the first. (a) A wasm3 guest is currently
  never timer-preempted -- `process_preempt_from_irq` refuses a kernel-mode
  frame outright (`src/kernel/process.c`, `if (from_kernel) return 0;`), so a
  guest loop with no host call holds its CPU until it returns and one heavy app
  stalls the desktop (`architecture/11`, *Which Workloads Reach Ring 3*).
  (b) `src/kernel/wasm3/link.c` is ~3,400 lines of 103 hand-written host-call
  shims that exist only because the interpreter runs in-kernel and can call
  kernel functions directly. In ring 3 they become syscalls into the SAME
  dispatch WARP already uses (`abi/generated/c/wasmos_ring3_dispatch.inc`), so
  there is one implementation per host call instead of two. Most wasm3/WARP
  divergences fixed to date were two copies of one rule drifting apart.

  Reuse rather than invent -- all of this is built and proven for WARP:
  the `WARP_R3_*` VA layout (`src/kernel/include/warp_ring3.h`: linmem RW, HC
  stub page R-X with `WARP_R3_HC_STUB_BYTES` per call, entry/ret trampolines,
  256 KiB user stack), the `READ|EXEC|USER` mapping in
  `src/kernel/warp/ring3_trampolines.c`, the per-architecture entry into user
  mode and host-call argument access (`arch_warp_r3_enter`,
  `arch_warp_r3_hostcall_arg` in `src/kernel/include/arch/warp_ring3_arch.h`),
  and the embedded-blob-into-a-process loader pattern in
  `src/kernel/kernel_ring3_probe_runtime.c`.

  A second compile of `libs/wasm3` is unavoidable and is the right shape:
  today its objects compile through the `kernel` toolchain profile
  (`src/kernel/BUILD.py` `WASM3_LIB`, flags in `scripts/buildgen/toolchains.py`),
  which carries `-mcmodel=kernel` (top-2 GiB
  addressing, wrong for a user VA) and links against kernel symbols. A separate
  link unit makes "no kernel symbols" a **link error** instead of a runtime #GP.

  Phases, each independently verifiable:
  1. **Spike.** Build `libs/wasm3` plus a minimal ring-3 platform layer as a user
     blob; map it R-X per process with a private RW data copy and a user stack;
     `iretq` to it; run a trivial module whose only host call is `console_write`
     through the HC stub page. Answers the three unknowns at once: does it link
     with no kernel symbols, does entry/exit work, is writable state per-process.
  2. **Generated ring-3 host-call client.** A new emitter in
     `scripts/gen_abi_hostcalls.py` producing syscall stubs (`RAX = 0x100 + id`);
     the `m3ApiRawFunction` bodies become those stubs. Deletes the 103 kernel
     shims.
  3. **Linear memory** at `WARP_R3_LINMEM_BASE`, grown by syscall. Expect
     surgical edits in `libs/wasm3/source/m3_env.c` -- it has been patched
     exactly here twice already (`d7f644f02c`, `fbb5b0dc81`), which is the
     accepted last resort for this file, kept minimal.
  4. **Heap and libc** from a user RW region. This RETIRES most of
     `src/kernel/wasm3/shim.c`: the per-pid heap table, the CPU-local heap
     binding, its 42 spinlock calls and its `preempt_disable` all exist solely
     because one in-kernel interpreter multiplexes every wasm process. One
     interpreter per address space removes the multiplexing, not just the lock.
  5. Flip wasm3 apps onto the ring-3 path and delete the in-kernel execution
     path.

  Done when: a wasm3 guest is preempted (a full-frame blitting app stays
  responsive AND leaves the desktop responsive), `wasm3/link.c`'s shims are
  gone, and both runtimes pass `run-qemu-test` plus the CLI suite.

  Risks: the user code model versus `-mcmodel=kernel`; wasm3 internals that
  assume a kernel-ish environment (`setjmp`/`longjmp`, allocator assumptions);
  and step 3, which is where the historical linmem aliasing bugs lived.
- [ ] [ENHANCEMENT][P2] Finish ring-3 hardening TODOs: drop `PML4[0]` from the kernel root once
  bootstrap no longer needs the low slot (`src/kernel/arch/x86_64/paging.c:338`
  `TODO(ring3-phase3)`); add process-local exception handling beyond the
  current `-11` kill (`src/kernel/arch/x86_64/cpu_x86_64.c:484`
  `TODO(ring3-phase5)`); handle stack allocations that can exceed the 512 MB
  higher-half window (`src/kernel/process.c:131` `TODO(ring3-phase2)`).
- [ ] [ENHANCEMENT][P2] Tighten the temporarily-broadened page-fault reason back to
  `EXEC_VIOLATION`-only once the ring-3 fault tests are stable
  (`src/kernel/arch/x86_64/cpu_x86_64.c:578`).
- [ ] [ENHANCEMENT][P2] Introduce allocation intents (`STACK`, `PGTABLE`, `DMA32`, `GENERIC`),
  then remove the low-memory DMA constraint from kernel stacks and page tables
  (`src/kernel/arch/x86_64/paging.c:31`; `architecture/06`:455-497).
- [ ] [FEATURE][P2] Decide and implement kernel reachability beyond the current 512 MB low
  window: full physmap or a bounded `kmap` cache (`architecture/06`).
- [ ] [ENHANCEMENT][P2] Route pointer-bearing syscall/IPC entry paths through
  `mm_user_range_permitted` (`src/kernel/memory.c:1204`).
- [ ] [ENHANCEMENT][P2] Replace the 64-bit-bitmap linmem-slot ceiling with a growable pool so
  concurrent linear-memory slots are bounded by memory, not 64
  (`src/kernel/linmem_slots.c:15` `TODO(linmem-pool)`).
- [ ] [ENHANCEMENT][P2] Retire `PROCESS_MAX_COUNT` (48) and `THREAD_MAX_COUNT`
  (128), moving `g_processes[]` and `g_threads[]` onto `idtable` so live processes
  and threads are bounded by memory rather than by a compile-time constant. Spawn
  currently fails outright past 48 processes (`src/kernel/process.c:42`,
  `src/kernel/thread.c:9`, `FIXME(process-list)`).

  This is a storage swap, not an identity change: `pid` and `tid` already come
  from monotonic counters (`g_next_pid`, `g_next_tid`), not from the slot index,
  so nothing outside these two files depends on an element's position. `idtable`
  already provides the needed shape -- id-keyed lookup, chunked growth, and
  `idtable_release_owner` for teardown -- and the endpoint table is precedent.

  Three things make it more than a mechanical substitution:

  - **`PROCESS_MAX_COUNT` also sizes three unrelated per-process side tables**,
    each indexed by process slot: `g_wasm_driver_registry`
    (`src/kernel/wasm_driver.c:26`), `ND_HEAP_SLOTS`
    (`src/kernel/native_driver.c:79`), and `g_syscall_ipc_call_slots`
    (`src/kernel/syscall.c:78`). Leaving these behind keeps the 48-process cap in
    disguise, so they have to become id-keyed too (or move into the process
    record).
  - **Roughly eighteen `for (i = 0; i < MAX; ++i)` scans** across `process.c`,
    `thread.c` and `wasm_driver.c` become iterations. `sched_event.c:98`
    documents its timeout sweep as O(`THREAD_MAX_COUNT`) and leans on the
    `g_sched_timeout_next` hint to stay cheap; that cost model needs re-checking
    against unbounded storage.
  - **`idtable` recycles ids after the id space wraps** (`src/shared/idtable.c`),
    whereas the current counters are monotonic for the kernel's lifetime. Reused
    pids/tids must be checked against `process_wait` and `thread_join`, which
    park on a target id and would otherwise be satisfiable by an unrelated
    later process.
- [ ] [ENHANCEMENT][P2] Replace the global shared-region cap, make context region sizing
  configurable, and add committed/resident (RSS) memory accounting for `ps`
  (`src/kernel/process.c:2492` `TODO(memory-rss)`; `architecture/06`:507-512).
- [ ] [CLEANUP][P3] Wire the kernel-thread trampoline into PM launch policy and delete the
  legacy trampoline (`src/kernel/process.c:1503,1771`).
- [x] [BUG][P1] Fix the `warp_ring3_dispatch` `proc_info_stats` ctx bug. Fixed in
  1870887f1, which replaced the hand-written cases with the generated
  `wasmos_ring3_dispatch.inc`: `emit_ring3_dispatch` passes ctx as the
  (arity+1)-th argument, so `HC_PROC_INFO_STATS` (five parameters) takes it from
  `a5`. Confirmed against the generated table; no hand-written case remains.
- [ ] [FEATURE][P2] Extend DMA isolation to an IOMMU domain model (VT-d/AMD-Vi) and add
  non-coherent cache-maintenance hooks before targeting non-coherent hardware
  (`architecture/12`:88,618,625).
- [ ] [ENHANCEMENT][P2] Harden the boot and native ELF loaders with checked arithmetic for
  program-header offsets, segment file/virtual ranges, boot-info layout totals,
  and cursor advances; reject values that overflow allocation sizes or boot ABI
  fields before copying.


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
- [ ] [ENHANCEMENT][P2] Validate the initfs higher-half alias. The pointer fixup assumes initfs
  lies inside the 512 MiB shared window; a higher firmware placement yields an
  unmapped pointer with no diagnostic (`src/kernel/kernel_boot_runtime.c:69`).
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
- [ ] [ENHANCEMENT][P2] Pack `EFI_ADDRESS_SPACE_DESCRIPTOR`. Without
  `__attribute__((packed))` the padding disagrees with the ACPI byte stream it
  mirrors; harmless only because nothing reads it (`src/boot/uefi.h`).
- [ ] [ENHANCEMENT][P2] Give the 64 KiB boot stack a real output section.
  `linker.ld` reserves it by address arithmetic only, so no program header
  allocates or zeroes it; it works because entry.S's 2 MiB identity map happens
  to cover the range (`src/kernel/arch/x86_64/linker.ld`).
- [ ] [ENHANCEMENT][P2] Clear `bootstrap_pd_high` entries 32..511 in `_start`. Only
  the first 32 are written, unlike the three upper-level tables, so their
  contents depend on section placement (`src/kernel/arch/x86_64/entry.S`).
- [ ] [DOCS][P2] Correct `architecture/06-memory-management.md:112`: it states
  `paging_clone_low_slot_in_root` copies PML4[511]; it deep-copies PML4[0], the
  low identity slot. PML4[511] is copied by `paging_create_address_space`.

- [x] [BUG][P1] Refuse a fault against a region with `phys_base == 0` instead of
  mapping physical page 0. The fault path and `mm_ensure_user_range_mapped` take
  the page from `mm_region_backing_page`, which answers 0 for a region without
  backing, and both refuse it (`test_mm_regions`).
- [x] [BUG][P1] Balance `mm_shared_map`'s pin in `mm_shared_unmap`. Obsolete: the
  `mm_shared_*` registry was removed with the shmem subsystem in a66ede51.
- [x] [BUG][P2] Reclaim a shared region that is created and never used.
  Obsolete: `mm_shared_create` was removed with the shmem subsystem in a66ede51.
- [ ] [DOCS][P2] Remove the shmem subsystem from the documents that still
  describe it (removed in a66ede51): `architecture/06-memory-management.md`
  §"Shared Memory" (the whole `mm_shared_*` API and its pin rules),
  `architecture/11-ring3-isolation-and-separation.md` (the `mm_shared_grant`
  isolation rule and invariant 6), `architecture/25-diagnostics-status.md`
  (the console ring "allocated as a shared-memory region"),
  `LOCK_HIERARCHY.md` (`g_shared_lock`), and the comments in
  `src/kernel/include/serial.h` and `src/kernel/physmem.c` that name
  `mm_shared_create`. Each needs what replaced it, mostly the transfer-buffer
  registry (`architecture/12-dma-transfers.md`).
- [x] [BUG][P2] Give `capability_dma_commit` a matching release, a clamp to
  `dma_max_bytes`, and an overflow check. Replaced by `capability_dma_charge`,
  which refuses a charge past the budget (no wrap: it compares against the
  remainder) and `capability_dma_refund` for an abandoned reservation. A region
  that was mapped stays pinned until the context is reaped, which releases the
  whole record, so a successful charge needs no release.
- [ ] [ENHANCEMENT][P2] Make `kernel_boot_run_low_slot_sweep_diagnostic` behave like
  its name. It mutates every root it visits, returns nothing, and stops at the first
  failure -- leaving later processes with their low slot intact and no indication
  which ones (`src/kernel/kernel_boot_runtime.c`).
- [ ] [CLEANUP][P3] Remove the dead branch in `paging.c` whose
  `if (pt[pt_idx] & PT_FLAG_PRESENT)` arm is byte-identical to its fallthrough.
- [ ] [CLEANUP][P3] Resolve the unused serial driver-hook surface:
  `serial_set_driver`'s `put_char`/`read_char` hooks are never invoked (only
  `.init` is honoured, because `serial_transmit`/`serial_read_char` address COM1
  directly by design), and `serial_set_driver`, `serial_get_driver` and
  `serial_console_ring_ptr` have no in-tree callers (`src/kernel/serial.c`).
- [ ] [CLEANUP][P3] Remove or wire up `g_mem_service_reply_endpoint`: memory_service
  registers and stores it, and nothing ever reads it
  (`src/kernel/memory_service.c`).
- [ ] [BUG][P3] The early-log host calls copy the kernel log without the serial
  lock: `serial_early_log_size` and `serial_early_log_copy` (`src/kernel/serial.c`,
  callers in `src/kernel/wasm3/link.c` and `src/kernel/native_driver.c`) read
  `kmsg` while another CPU appends, so the result can be torn, and on aarch64 the
  bytes are not ordered against the size. `serial_kmsg_read` is the consistent
  reader; the early-log path should go through it (bouncing in small chunks, as
  it holds interrupts off). Found by the weak-memory audit.
- [ ] [BUG][P3] Two stats/trace-only races on SMP: `nd_heap_set` guards
  `g_nd_heap_pid`/`g_nd_heap_bytes` with `critical_section_enter`, which only
  disables preemption on the calling CPU -- it neither masks interrupts nor
  excludes other CPUs -- so two CPUs can claim the same empty slot and readers
  can see a torn pid/bytes pair; the table needs a spinlock
  (`src/kernel/native_driver.c`); `timer_poll` clears
  `g_timer_log_pending` with a plain load and store that any CPU may race
  (`src/kernel/timer.c`). Neither affects anything beyond memory statistics and
  `WASMOS_TRACE` output. Found by the weak-memory audit.

## Scheduler, Threads, and IPC

Source: `architecture/07-scheduling-and-preemption.md`,
`architecture/08-threading-and-lifecycle.md`,
`architecture/09-process-and-ipc.md`, `architecture/29-threadable-scheduler.md`,
`architecture/30-ipc-direct-switch.md`, `architecture/32-coroutines-futures-promises.md`,
and `architecture/33-completion-ports.md`.

- [ ] [BUG][P1] Honour a pending reschedule on the return from a syscall. A timer
  tick preempts a guest only when it lands in user-mode code
  (`process_preempt_from_irq` returns early for `ARCH_IRQ_FRAME_KERNEL`), and
  nothing checks `process_should_resched()` on the syscall exit path
  (`syscall_dispatch`, `src/kernel/syscall.c`). A guest whose loop is almost all
  non-blocking host calls -- a select that returns at once, a drain -- therefore
  keeps its CPU indefinitely, and every thread queued behind it on that CPU
  starves while the other CPUs idle. Seen as a whole-system wedge after a font
  service restart, when gfx_smoke's closed libui demo left messages on an
  endpoint in its select set (fixed in the app; the kernel gap remains).
  Diagnosis: the guest stopped under gdb shows the spinning CPU in a host call
  (`warp_ipc_drain`) and every other CPU in `idle_entry`.
  Done when: a guest looping on an always-ready `select_wait_timeout` + drain
  does not stop other processes on its CPU from running.

- [ ] [BUG][P2] `test_process_lifecycle_smp2` aborts intermittently with
  `[KPANIC] spawn publish NEW->LIVE failed (a=469 b=4)` after its failure-
  injection passes ("spawn failing at ...: 65 failed, then rc=0"). Seen once in
  a local run-kernel-unit-tests (2026-12-06, macOS host); the suite passed 10
  reruns in a row right after. A host SMP race in the spawn publish step, not
  attributed to any change. Done when: the publish step's precondition is
  understood and the case passes a few hundred loop runs.

- [ ] [BUG][P1] The process manager drops a reply that meets a full client queue.
  A send is never blocked (`IPC_QUEUE_DEPTH` 32, `src/kernel/include/ipc.h`): a
  full destination refuses it with `IPC_ERR_FULL`. `pm_service_reply_ok`
  (`src/kernel/process_manager_services.c`) and the PM's other reply paths send
  once and give up with `WASMOS_ERR_PROC_PM_REPLY_SEND`, so a client whose
  endpoint is momentarily full -- a READDIR's stream frames fill it in one
  burst -- never gets its answer and waits forever. Name-watch BIND events are
  kept and redelivered (`service_name_watch_retry_pending`); replies are not.
  Seen as a libui window that never opened: explorer started a listing before
  its gfx/font watches were answered, the SUBSCRIBE_NAME reply was refused
  (lsipc: the endpoint had 10 refused sends, and no peer but fs-manager and the
  PM), and the window waited on it with no deadline (about 1 run in 8 of
  test_explorer's six windows). explorer now lists only once its window is
  ready; the PM gap remains for any client that takes a burst while it waits.
  fs-manager and the font service retry a refused reply with a yield between
  tries; the PM runs every process's requests, so blocking it on one client is
  not an option -- it needs a deferred reply (keep the answer, send it when the
  client has room) or kernel-reserved reply capacity.
  Done when: a client that fills its own endpoint while a PM request is in
  flight still receives the reply.

- [ ] [FEATURE][P2] Add scheduler/process observability: committed-memory-aware process
  reporting (feeds `memory-rss`), scheduler latency/stall counters, and useful
  per-process metrics.
- [ ] [FEATURE][P2] Define a fairness/budget policy now that the priority bands are actually
  wired (`pm_sched_prio_for_flags` → `process_set_main_prio`); measure first and
  keep the existing preemption and SMP regression gates.
- [ ] [FEATURE][P2] Surface futex to userspace. The kernel primitive exists (`futex_wait/wake`
  in `src/kernel/futex.c`, WASM hostcalls at `src/kernel/wasm3/link.c:3800`) but
  is absent from libc `api.h` and the native `int 0x80` path; user mutexes still
  yield-spin (`src/libsys/wasm/include/wasmos/mutex.h:44`,
  `src/libsys/native/include/wasmos/libsys_native.h:296`,
  `src/libc/include/wasmos/mutex.h:44`). Add the declarations + native syscall
  and make the user mutex consume it.
- [ ] [ENHANCEMENT][P2] Promote libsys event-loop intents into the shared future/promise contract
  with one receive pump per endpoint and request-id/generation cancellation.
- [ ] [CLEANUP][P3] Remove the legacy `process_block_on_ipc` shim once all callers move to the
  select/idle-wait path (`src/kernel/process.h:225`, `src/kernel/process.c:1588`).
- [ ] [DOCS][P2] Reconcile `architecture/30-ipc-direct-switch.md` (fully unimplemented; its
  header flags conflict with the futures direction) with the futures model, or
  formally drop it. Do not add a direct-switch API that reintroduces nested
  blocking IPC.
- [ ] [FEATURE][P2] Define a PM-mediated cooperative lifecycle-control protocol over IPC:
  capability-gated shutdown/cancel, acknowledgement, deadline-based escalation
  to `process_kill`, and event-loop safe points. No POSIX signal handlers or
  arbitrary asynchronous thread interruption.
- [ ] [ENHANCEMENT][P2] Normalize request-id validity across WASM and native `libsys` (signed vs
  unsigned wire representation and the reserved invalid value).
- [ ] [BUG][P1] Make console-backed libc `read`/`write` reject or chunk counts beyond the
  `int32_t` ABI limit and return the actual byte count from the console backend.
- [ ] [FEATURE][P2] Defer true WASM parallelism and hard coroutine preemption until runtime
  locking/reentrancy has a dedicated design and validation plan.
- [ ] [FEATURE][P2] Implement completion ports (`architecture/33`, design proposal only): a
  kernel-owned bounded CQ with notification doorbells and generation-tagged
  operation tokens, as a batched completion source for the future/promise
  runtime and high-rate networking.
- [ ] [FEATURE][P2] Green-thread coroutine runtime (`architecture/32` §52, spike): re-base the
  WASM coroutine substrate onto stackful **green threads** (M:1 — many coroutines
  on one OS-scheduled entity per instance), suspending guests at the host-call
  boundary rather than the §51 stackless C baseline. Public API stays
  coroutine/future vocabulary (never `thread_create`; `thread_*` demoted to hidden
  substrate). Engines stay untouched (0 `libs/warp`; 0–10 `libs/wasm3`): WARP rides
  the kernel thread switch at the ring-3 host-call trap (single-invocation already
  works via `process_yield`; concurrent coroutines need per-coroutine ring-3 stacks,
  ~100–200 LOC glue), wasm3 runs `m3_Call` on a switchable C stack (per-coroutine
  operand buffers). Expose the primitives as a generated host-call family so all
  languages — including **AssemblyScript**, which cannot link the C runtime — are
  first-class (closes the AS-has-no-coroutines gap and retires `coroutine.{rs,go,zig}`).
  Invariants: waits yield through the scheduler (never block the OS entity);
  cooperative safepoints for compute-bound coroutines. Boundary: concurrency
  in-process (coroutines), parallelism across processes (no M:N). Decision record:
  native stackless engine support (stack-switching proposal / split state machines)
  **declined** — only buys a coroutine-count scale WASMOS won't reach, at the cost
  of forking two vendored engines + continuation surgery on a single-pass JIT.
  Migration must keep the net stack + TLS green throughout.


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
- [ ] [ENHANCEMENT][P2] Initialise `g_user_mutex_lock` with `ksync_spinlock_init`.
  It is never initialised, benign today only because all-zero storage happens
  to be a valid unlocked `spinlock_t` (`src/kernel/user_mutex.c`).
- [ ] [CLEANUP][P3] Remove `process_t::wait_event` and `process_t::wait_target_pid`.
  Nothing waits on or signals the event, and the pid field is only ever written
  0; real waiters park on `thread_t` and `process_wake_waiters` scans the thread
  table (`src/kernel/include/process.h`).
- [ ] [CLEANUP][P3] Resolve `thread_find_main_for_pid`: it returns the first slot
  with a matching `owner_pid` rather than consulting the owner's `main_tid`, so
  it is not the main thread for a multi-threaded process. Zero callers today
  (`src/kernel/thread.c`).
- [ ] [CLEANUP][P3] Retire `poll_watcher_t::user_data` (stored by `poll_struct_add`,
  never read) and either raise or remove `POLL_EV_OUT`/`POLL_EV_CLOSE`/
  `POLL_EV_KERNEL`, which are declared but never signalled
  (`src/kernel/include/poll.h`).

- [ ] [ENHANCEMENT][P2] Make `ipc_endpoint_owner_context` distinguish its outcomes.
  It returns 0 for a rejected argument, for an endpoint that does not exist, and
  for an endpoint owned by the kernel -- because `IPC_CONTEXT_KERNEL` *is* 0
  (`src/kernel/ipc.c:87`). Its only caller (`ipc_send_from`, `ipc.c:269`) is
  reached solely when the sender is not the kernel, where every one of those three
  cases must deny, so the answer is right today for reasons the function cannot
  express.

  That is the hazard rather than a live bug: a second caller, or a guard that
  learns to treat kernel-owned sources as permitted, would read 0 as "the kernel
  owns it, allow" and admit a forged source endpoint. Return the owner through an
  out-parameter with a status, as the endpoint lookups already do, so "no such
  endpoint" and "owned by the kernel" stop sharing a value.

- [ ] [CLEANUP][P1] Retire blocking IPC from app and service CALL SITES, then delete
  the blocking primitives that only those call sites use.

  NEW synchronous request/reply is banned outright (`AGENTS.md`, "Never Do"), so
  this list only shrinks. It cannot be enforced by a lint check: the call sites
  below are still present, so a check would flag the tree rather than the change.
  Convert the ones in files you touch, as with bare `-1`s.

  Nothing gates the start:
  the four AS drivers (keyboard, mouse, serial, rtc) are already `@coroutine` entry
  points driven by libc's pump, and the future/promise bridge is live in net-stack
  and on the CLI's VT path. Sequenced, because the order is forced by what gates
  what:

  1. **AssemblyScript surface that is still blocking**: five `ipc_recv(...)` sites
     in `src/libc/assemblyscript/wasmos.ts`, eight `ipc.call` sites in
     `src/libui/assemblyscript/libui.ts`, three in `src/utils/date/date.ts`, and
     `examples/assemblyscript/minesweeper`. libui.ts is the one that matters: every
     AS UI app inherits its blocking behaviour, so a UI cannot service input while
     it waits on the compositor.
  2. **C**, ~36 files and not uniform. cli, fs_manager, virtio_net, pci_bus and the
     net_tcp_* examples already touch futures, so they are partial conversions; the
     utils and examples are shallow. cli (5) and fs_fat (5) are the bulk, and
     two sites carry a named hazard:
     - fs_manager no longer waits on a backend (every request is a record in
       `fs_manager_pending.h`, completed from the reply endpoint), but still makes
       its startup calls to the PM synchronously: the `fs.vfs` registration and
       the `fs.backend` class subscription and lookup (`fsmgr_pull_all_backends`,
       which carries the TODO). They are safe only because nothing spawns by path
       before fs-manager has started.
     - the CLI's PM/FS/spawn paths still block on
       `wasmos_ipc_select_one(g_reply_endpoint)` (`cli.c` ~1111, ~1381, ~1404,
       ~2076), and `cli_register_vt_writer` / `cli_set_vt_mode` drain the VT
       endpoint directly at init, which is why the CLI is structurally blind to
       input while a command waits (Ctrl+C during a long command cannot work).
       Converting these is the prerequisite for collapsing the CLI's two endpoints
       onto one, and then for replacing the `g_phase`
       (`INIT/PROMPT/READ/WAIT_IPC/FAILED`) machine with a coroutine per command.
       Do not collapse the endpoints first: sharing one endpoint while those
       blocking receives remain just moves the input loss into them.
     - `examples/c/gfx_smoke/gfx_smoke.c` drives its three raw-protocol windows
       (create, surface exchange, title, present, refusal checks) through
       blocking `send_gfx` calls; it is a scripted test, so it converts as a
       step machine on one loop. Its libui demo window is already
       asynchronous.
  3. **Zig / Rust / Go**, small: gfx_compositor, `libc/rust/wasmos.rs`, tetris,
     `libc/go/wasmos.go`. font_service's font reads are intents on its event
     loop (the hand-rolled 50 ms x 200 poll is gone); its startup
     `svcRegister` and `svcLookupRetry` remain.
  4. **Delete the primitives** -- `ipc_select_one`/`ipc_recv` host calls,
     `wasmos_ipc_call*`, `wasmos_sys_ipc_call_native`, and the synchronous
     request/reply wrappers in libc, libsys and the native shims. Only meaningful
     after 1-3; doing it earlier is a flag day.

  **Syscall 6 (`WASMOS_SYSCALL_IPC_CALL`) is independent and can go now.** Its
  libc wrapper `wasmos_sys_ipc_call` has zero callers, and the kernel handler at
  `src/kernel/syscall.c:724` is reachable only through it. Removing it also
  removes the reply-replay surface that `syscall_ipc_request_id_issued` guards.
  Do not confuse it with `wasmos_sys_ipc_call_native`, which is the native
  vtable path and has live callers.

  **`ipc_endpoint_wait_for` stays.** A coroutine still has to park somewhere: the
  bottom of an event loop must block or the CPU spins, which is the whole point of
  the idle/yield-spin work (native drivers already call `api->ipc_wait` so the CPU
  can reach idle/hlt). So the target is not "no blocking anywhere" but exactly one
  sanctioned blocking point per component, at the bottom of its loop -- and none in
  a call site, where blocking is what makes a component unable to service anything
  else while it waits.
- [ ] [ENHANCEMENT][P3] `sched_event`'s timeout scan reads `t->state` of threads
  on other CPUs with plain loads and without `g_thread_table_lock`
  (`src/kernel/sched_event.c`, the RUNNING/READY/BLOCKED checks in the deadline
  loop), while `thread_set_state` and `thread_wake_if_blocked`
  (`src/kernel/thread.c`) write it with plain stores under that lock. The
  decision is re-checked under the wake handshake, so no wrong outcome is
  known, but it is a data race in the C model. Removing it takes both sides:
  relaxed atomic loads in the scan AND atomic stores at every writer of
  `t->state` (or the scan taking the table lock). Found by the weak-memory
  audit.

## Runtime, Packaging, and Service Discovery

Source: `architecture/13-runtime-and-packaging.md`,
`architecture/14-libsys-and-service-runtime.md`, and
`architecture/15-drivers-and-services.md`.

- [ ] [BUG][P2] The wamos-script broker is started only by a kernel self-test:
  `kernel_selftest_spawn_script_broker` (`src/kernel/kernel_selftest_runtime.c`)
  spawns it and then drives initfs `apps/hello.rc` through it, and nothing else
  starts it, so the system's `#!` support depends on a test running at every
  boot. With `WASMOS_BOOT_SELFTESTS` off the call is kept for that reason. Start
  the broker as a service (sysinit or a supervised unit) and leave the test only
  driving it.
- [ ] [FEATURE][P2] Give the non-C entry shims a real `argv`. The C `crt1`
  (`src/libc/src/startup.c`) now calls `main(argc, argv)` from
  `wasmos_startup_argv()`, but the Rust, Go, Zig and AssemblyScript shims
  (`src/libc/{rust,go,zig,assemblyscript}`) still call their `main` with an empty
  argument list, so a guest in those languages must read `wasmos_startup_args`
  and tokenize it. Port the same split per language, with a guest test per
  language that passes an argument and asserts it lands at index 1.
- [ ] [FEATURE][P3] Carry the program name in the startup contract so `argv[0]` can
  be one. `wasmos_spawn_info_t` (`src/drivers/include/wasmos_spawn_info.h`) has no
  name field, so `wasmos_startup_argv` fills `argv[0]` with an empty string
  (`TODO` at `src/libc/src/spawn_info.c`). The header is versioned and
  append-only, and PM already parses the `.wap` package name; adding it means the
  header field, a `version` bump, the native `api->spawn_info` path, and the
  accessor in every language.
- [ ] [CLEANUP][P3] Retire the hand-rolled argument tokenizers now that
  `wasmos_startup_argv` exists: `src/utils/host/host.c:48` (`first_token`),
  `src/utils/curl/curl.c`, `src/utils/ip/ip.c`, and
  `src/services/wasmos_script/wamos_script.c` each split the argument string
  themselves. Each conversion is a behaviour-preserving switch to `main(argc,
  argv)` and needs its own guest check.
- [ ] [ENHANCEMENT][P2] Close the remaining WARP refinement TODOs (host-call coverage itself is
  broad): audit `libs/warp` for mutable state shared between modules
  (`FIXME(smp-warp)` at `warp_runtime_enter`, `src/kernel/warp/shim.cpp`); write-combining
  PAT for framebuffer/scanout (`link.cpp:2145`); enable W^X once kernel paging
  supports per-4K remap, and define `MemUtils::setPermissionRX`/`RW`/`RWX`
  (`src/kernel/warp/mem_utils_kernel.cpp`), which are deliberately undefined until
  then. Provide a supported
  alternative to the vendored-runtime-pointer shim without modifying `libs/warp`.
- [ ] [FEATURE][P2] Make WARP multithreaded WASM either functional (locate the owner module
  bytes so VM threads run under WARP — `src/kernel/warp_driver.cpp:952`
  `module_bytes = nullptr`) or explicitly unavailable at the API boundary.
- [ ] [BUG][P1] Fix (or confirm resolved) the WARP ring-3 delegated-executor argv
  coherence bug: `wasmos_script`'s first xfer-buffer read of argv can read as
  zero because the kernel higher-half alias and the ring-3 user-VA view diverge
  for that page (wasm3 is unaffected). Verify against a repro before asserting
  fixed (`architecture/13`:549-551; STATUS known non-green path).
- [ ] [BUG][P1] Restore prior linear-memory PTEs on a wasm3 `xfer_buffer` unmap
  instead of only dropping the overlay tracking entry (`src/kernel/wasm3/link.c`
  `FIXME(xfer-unmap)`).
- [ ] [ENHANCEMENT][P2] Replace the wasm3 parent-name spawn heuristic with explicit per-process
  identity (`src/kernel/wasm3/link.c:589` `FIXME`).
- [ ] [BUG][P1] Track native VM `malloc`/`free` per-PID so a reaped process's native heap
  pages are reclaimed (`src/kernel/native_driver.c:597` `TODO(nd-vm)`; native
  services are currently long-lived, so this leaks).
- [ ] [FEATURE][P2] Complete executable-broker handoff: route non-builtin subsystem handler
  kinds to a userland broker instead of returning `-1` (`src/kernel/wasmos_app.c:797`),
  ensure delegated argv/transfer-buffer reads are coherent, define failure
  handling, and add end-to-end broker tests.
- [ ] [FEATURE][P2] Finish service-class discovery lifecycle: enumeration,
  add/remove/death notifications, capability-gated registration, and consumer
  migration where class lookup removes hardwired provider names.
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
- [ ] [FEATURE][P1] Supervise the storage and network chains. Decided: clients
  REBIND to a restarted driver where they can, so a restart costs a delay, not
  the open files or sockets above it; `parent=` (the supervisor's restart
  cascade) is only for a client that cannot. A block driver's restart leaves the
  disk's content unchanged and a lost request is idempotent per LBA, and a NIC's
  leaves its MAC unchanged and a lost frame is packet loss, so both can be
  rebound. Done: virtio-blk, ata and virtio-net are supervised (ata respawns from the
  initfs, which it does not serve), fs-wfs on a whole disk follows its
  restart (`wfs_block.h`), as does fs-fat (`fat_block.h`), and
  partition-manager rebinds a disk to its restarted driver, so a filesystem on
  a partition carries over too. All three hold a transfer across the restart
  and resend it to the successor (`WASMOS_BLOCK_HOLD_MS`). net-stack keeps
  `eth0`, its addresses and its sockets across virtio-net's restart and rebinds
  it to the successor by class instance. fs-manager submits the backend of
  every mount it places as a unit (`<driver>@<mount>`) and retracts it on
  unmount; a backend's restart brings its mount back. Open:
  - partition-manager's hold of a transfer that was ON THE WIRE when the driver
    ended (`diskGone`) has no deterministic test: the QEMU test reads right after
    `svc kill` and cannot choose whether its read is in flight at the kill or
    begun after it, and the driver has no host harness.
    `test_partition_inflight.zig` covers the table's side of it.
- [x] [BUG][P3] Let a restarted PCI driver that falls back to INTx get its
  interrupts back. Fixed: `PCI_IPC_INTX_ENABLE_REQ` (pci-bus) turns bus
  mastering on and clears INTx Disable for the function's driver; virtio-blk
  and virtio-rng send it on their INTx path without waiting and hold their
  work until the answer (`VirtioBlkIntxFallbackTest`, `vectors=0`). The
  virtio-rng case has no failing test: its fill polls the used ring between
  timed waits, so under QEMU it completed without the interrupt. virtio-net
  sends it too since it is supervised (`NetStackDriverRestartIntxE2ETest`,
  likewise passing without it: its INTx path drains RX on a timer).
- [ ] [FEATURE][P3] A one-step operator restart for supervised units (`svc
  restart`). Stop and start exist (`SUPERVISOR_IPC_STOP_REQ`/`_START_REQ`); a
  restart is the two in sequence, and a stop takes effect only when the
  instance has ended, so the operator waits for the `stopped` line between
  them. A restart request would kill the instance with a pending stop that
  respawns it uncounted, as a parent's restart does for its children.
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
- [ ] [TEST][P3] QEMU itself crashed in CI: SIGSEGV in
  `address_space_translate_for_iotlb` under MTTCG, run 44799393421, battery
  `filesystem` on `warp_smp` (artifact `qemu-crash-filesystem-warp_smp`, with the
  symbolized core). It recurred as exit -11 before the prompt in run
  45066741384, battery `networking` on `warp_smp`
  (`test_net_stack_udp_echo_e2e` setUpClass), and again in run 45618728964,
  battery `scheduler-and-ipc` on `x86_64_warp_smp` (`test_ipc_wakeup`
  setUpClass, exit -11 before the prompt; backtrace `tlb_set_page_full` <-
  `x86_cpu_tlb_fill` <- `do_interrupt_all` on an MTTCG vCPU thread), and in
  run 45697704447, battery `filesystem` on `x86_64_wasm3_smp`
  (`test_virtio_blk` setUpClass during device-manager bring-up, the same
  backtrace down to `address_space_translate_for_iotlb`, artifact
  `qemu-crash-filesystem-x86_64_wasm3_smp`). Four occurrences, every one under
  MTTCG with an interrupt being delivered, on both runtimes. The
  earlier reruns passed. A crash inside
  QEMU's softmmu TLB fill is QEMU's, not the guest's, unless the guest left a
  page table pointing at an unbacked MMIO region; if it recurs, check the
  faulting guest address in the core against the guest's last mappings before
  filing it upstream.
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
- [ ] [FEATURE][P3] Tie a unit's lifetime to its submitter, and device-manager's
  units to their device. The mechanism exists: `SUPERVISOR_IPC_RETRACT_REQ`
  withdraws a unit and its `parent=` subtree without a failure. Nothing calls
  it on a submitter's death, because no submitter in the tree would use it:
  sysinit exits cleanly after submitting (its units must outlive it), and
  device-manager and fs-manager are critical, so their death ends the system.
  It becomes needed with the first restartable submitter (an `svc.control`
  holder that is not critical); the supervisor would record the submitter's
  source endpoint per unit and await its hangup (`ipc_peer_await`). Device
  removal has no trigger either: no hotplug, and
  `DEVMGR_UNPUBLISH_BLOCK_DEVICE` only retires partition records. Wire the
  retraction there when a removal path exists.
- [ ] [ENHANCEMENT][P3] Opt the boot services into liveness probes. The mechanism is
  in place (`PROC_READY_FLAG_LIVENESS`, the event loop answers), but no boot
  service sends the flag, so a hung vt, logger or cli is never detected. Decide
  per service; the risk is a false kill under MTTCG or a 1-CPU config, which is
  what `supervisor.timescale` and `probe=` exist for.
- [ ] [ENHANCEMENT][P3] Bound reboot loops under `supervisor.on_critical=reboot`: a
  critical unit that dies on every boot reboots forever
  (`src/services/supervisor/supervisor.c:240` `TODO`). Needs a boot counter that
  survives the reboot, on the ESP or a WFS volume.
- [ ] [TEST][P2] Exercise a keyboard and a mouse driver restart end to end. `svc
  kill` of `rtc@acpi:0070` is covered (`tests/test_supervisor.py`), but the
  harness types over serial, so the vt's and the compositor's rebind to a
  restarted `kbd` / `mouse` provider is verified by reading the code only. Needs
  PS/2 input injection through QEMU's monitor (`sendkey`) after the kill. On
  aarch64 the input driver is virtio-input (`virtio_input@...`, supervised by
  `default.aarch64.rules`), which `sendkey` reaches as well.
- [ ] [TEST][P2] Boot with the start order permuted. Add a debug knob that reverses
  or shuffles the non-critical spawns (the `service` lines of `sysinit.rc`, the
  order of device-manager rules) and a battery that boots N times with different
  seeds, asserting `[supervisor] boot complete` each time. Start order is not
  supposed to be a correctness property (`architecture/03`, invariant 5); this
  is the test that would show where it still is.
- [ ] [CLEANUP][P2] Replace the remaining startup lookups that poll with name watches
  (`wasmos_sys_svc_watch_*`, `architecture/09` "Name Watches"):
  `wasmos_sys_svc_lookup_retry` and hand-rolled retry loops in font_service,
  virtio_net, virtio_rng, virtio_blk, acpi_bus, pci_bus, ata, partition_manager,
  volume_manager and the gfx apps (gfx_smoke, libui, calculator). Their bound is
  a yield count, so how long they wait depends on CPU speed, and a provider that
  registers late or restarts is missed. Once the gfx apps await `gfx`, drop the
  `wait-svc gfx` line from `sysinit.rc`.
- [ ] [CLEANUP][P2] Retire device-manager's READY-gated driver spawns
  (`dm_spawn_sync_call`, `PROC_IPC_SPAWN_*_SYNC`) for watched spawns. They bring
  drivers up one at a time, each blocking device-manager until the driver's
  READY, and they are what keeps the PM's single sync-spawn slot in use.
- [ ] [FEATURE][P3] Warn when a service looks up or awaits a name its `[deps]` do not
  declare, so the declared graph stays honest. Route it to the kernel log, not
  the serial console, which CLI tests read.
- [ ] [ENHANCEMENT][P3] Read units from unit files instead of `sysinit.rc`
  `service` lines. The supervisor would load them itself, so sysinit, whose
  remaining job is submitting those lines, could be retired. Optional: the
  lines already carry every policy field a unit has.


- [ ] [BUG][P1] Bound `argc` in `wasm_driver_call` before marshalling. The wasm3 backend
  builds a fixed 4-slot argument array and passes `argc` straight to `m3_Call`;
  `wasm_driver_call_entry` checks, this path does not
  (`src/kernel/include/wasm_driver.h:96` `FIXME`).
- [ ] [CLEANUP][P3] Retire or build `wasm_chardev.c`. It is absent from the kernel source
  list, nothing calls its API, and no rule emits the
  `_binary_chardev_server_wasm_*` symbols it references
  (`src/kernel/wasm_chardev.c:8` `FIXME(chardev-dead)`).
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
- [ ] [BUG][P1] Make `realloc(ptr, 0)` free and return NULL in the wasm3 shim. It
  currently returns 0 without freeing -- neither the C contract nor
  leak-free (`src/kernel/wasm3/shim.c`).
- [ ] [ENHANCEMENT][P2] Reconcile the wasm3/WARP behavioural divergences a guest can
  observe, or document them as ABI: physical allocation floor for
  `block_buffer_phys` (512 MiB under WARP vs 2 GiB under wasm3); an
  out-of-linear-memory guest pointer traps the module under wasm3 but returns
  `BAD_POINTER` under WARP; `sched_ready_count` returns 0 under WARP rather than
  the live count; `wasi.random_get` fills zeros; `env.strlen` is wasm3-only;
  `wasm3_runtime_enter` disables preemption for the whole call while
  `warp_runtime_enter` does not.
- [ ] [FEATURE][P3] Atomic read-modify-write for guests. wasm3 and WARP execute
  the threads-proposal atomic loads, stores and fence only, so a guest built with
  `-matomics` that emits an RMW fails to compile at spawn. The one in-tree RMW is
  `wasmos_ringbuf_set_flags` (`src/drivers/include/wasmos/ringbuf.h` TODO),
  called only by the native net-stack today. A guest caller needs either
  single-writer flag words or RMW support in both runtimes, which would extend
  the sanctioned atomics patch recorded in `AGENTS.md`.

## ABI, Code Generation, and Error Handling

Source: `architecture/34-abi-idl-and-error-model.md`.

The IDL surfaces (`abi/errors.yaml`, `abi/hostcalls.yaml`, `abi/opcodes.yaml`,
`abi/constants.yaml`) and their generators are in place, swapped into the kernel,
both runtimes, the AOT tool and all five guest languages, and guarded by the
`quality` re-gen check; `STATUS.md` records that baseline. What remains is the
tail.

- [ ] [ENHANCEMENT][P3] Extend the typed request/reply stub generator (an optional `rpc:`
  block on a request opcode in `abi/opcodes.yaml`) beyond the `rtc` proof of
  concept, which generates a C future-returning stub (`wasmos_rpc_wasm.h`) and an
  AS synchronous one (`wasmos_rpc.ts`). Needed before it can carry more opcode
  families: model bit-packed args (`rtc` packs a time into arg words, so the stub
  exposes raw arg words and the packing stays hand-written), define the
  transfer-buffer borrow/release ownership contract for payload-carrying opcodes,
  add a native (`wasmos_sys_native_*`) flavour, and adopt it at a real call site
  (`src/utils/date/date.ts` onto `rtcIpcRead`). Roll out only if the ergonomics
  pay off — this is the optional tail of the ABI effort.
- [ ] [CLEANUP][P2] Convert `src/libui/include/wasmos/libui.h` off its 0/-1
  convention onto the packed codes in `abi/errors.yaml`. The root is
  `ui_send_gfx_raw`, which returns -1 for "the call failed" and "the reply was
  the wrong type" alike; `ui_send_gfx` forwards that, and roughly 70 `ui_*` entry
  points forward it again, so an app cannot tell a transport failure from a
  refused request. `ui_window_set_title` was converted with the transfer-buffer
  migration and is the shape the rest should take: propagate the primitive's own
  code where one exists, `WASMOS_ERR_GFX_*` where the failure is libui's own, and
  return the reply `status` unmodified. All current callers discard the value, so
  the change is source-compatible; the cost is that the conversion touches every
  entry point at once, which is why it is not a rider on a caller's change.
- [ ] [CLEANUP][P3] Unify the transport axis: `IPC_ERR_INVALID/PERM/FULL` in
  `src/kernel/include/ipc.h` duplicates `wasmos_status_t`'s `INVAL`/`DENIED`/
  `FULL` at the same values, and the same three names are redeclared in
  `fs_fat/fat_types.h` and `services/vt/vt_types.h`. Replace them with the
  generated transport constants. The packed migration covered the domain axis;
  this is the last duplicated status vocabulary. Deliberately left alone:
  `PM_SPAWN_INTERNAL_ERR_*` (internal by name) and `WAMOS_SCRIPT_ERR_*` /
  `SCRIPT_BROKER_ERR_*`, which are service startup/exit statuses returned from
  `initialize()`, not IPC reply codes.
- [ ] [BUG][P2] Make the ABI re-gen check fail loudly when PyYAML is missing rather
  than skipping. `scripts/gen_abi_*.py --check` prints
  `skipping (PyYAML is required ...)` and exits 0, so on a machine without
  PyYAML `ninja -C out/<dir> lint` reports success while verifying
  none of the generated ABI. That is not hypothetical: a `clang-format -i` sweep
  re-wrapped `abi/generated/c/wasmos_imports.h` and `wasmos_opcodes.h`, the
  local gate passed, and CI caught it only because its runners have PyYAML.

  A skipped check should be visible in the gate's exit status, or the gate
  should refuse to run without the dependency. Related: generated files are
  reformattable at all, so a formatter sweep can silently desynchronise them
  from their generator -- excluding `abi/generated/` from the format pass would
  remove the hazard at its source.

- [ ] [ENHANCEMENT][P2] Widen the advisory `-1` lint: it greps for a literal `return -1;`,
  which is why the `fs_init` reply-code default and the named `*_STATUS_` `-1`
  values were invisible to it. It should also flag a reply code arg that is a
  variable reaching `-1`, and any negative-int status enum defined outside
  `abi/errors.yaml`.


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
- [ ] [BUG][P2] Match the reply source in the AssemblyScript `ipc.call` as well. It
  checks the request id only, so a message carrying the right id from another
  endpoint is accepted; C, Go, Rust and Zig also require the source to be the
  endpoint the request went to (`src/libc/assemblyscript/wasmos.ts`).
- [x] [BUG][P1] Add `//go:linkname` beside `//go:extern` on `wasmFutureThen` and the four
  `wasmIPCFuture*` declarations. Without both, the symbols stayed undefined at
  link, so `Future.Then` and the `IPCFuture` methods failed to link for any Go
  guest that used them. Covered by `testThenAndIPCFutureReachC` in
  `tests/unit/test_wasm_coroutine.go`, the first caller of each.
- [ ] [BUG][P1] Replace the remaining bare `-1`/ad-hoc integers that cross a subsystem
  boundary with packed `abi/errors.yaml` codes: `PROC_IPC_ERROR` arg1 in
  `src/kernel/process_manager_spawn.c`, the PM spawn retry match in
  `src/kernel/kernel_init_runtime.c`, `irq_configure` (guest-reachable via
  the `irq_configure` host call, `src/kernel/arch/x86_64/irq_x86_64.c`),
  `framebuffer_map_high`/`framebuffer_fill`, `native_ipc_future_status`
  (`src/libsys/native/ipc_future_native.c`), the FAT zero-copy submit path
  (`src/drivers/fs/fat/fat_block.c:108` `FIXME`), `virtio_serial` (-2/-22/-38),
  the AssemblyScript serial/keyboard/mouse reply statuses, `ata.c`'s 1..5 status
  ints, and `chardev_server.c`.
- [ ] [DOCS][P2] Correct `BLOCK_ABOVE_4G`'s documented threshold. `abi/errors.yaml:335`
  says "above 4 GiB"; `block_buffer_check_phys` rejects at 2 GiB
  (`0x80000000`).
- [ ] [BUG][P1] Reconcile the wrong-owner code in `socket.c`: bind/connect/listen return
  `WASMOS_ERR_NET_INVALID` while close returns `WASMOS_ERR_NET_DENIED`
  (`src/services/net_stack/socket.c:22`).
- [ ] [CLEANUP][P3] Resolve the duplicate mutex API. `src/libsys/wasm/include/wasmos/mutex.h`
  and `src/libc/include/wasmos/mutex.h` define the same type and functions under
  different include guards; including both in one TU is a redefinition error.
- [ ] [BUG][P1] Correct or replace `logf`'s accuracy claim and implementation. The
  coefficients are the truncated `ln(1+t)` series, not a minimax polynomial, and
  the error reaches ~0.08 near `m -> 2`, which `powf`'s fractional-exponent path
  inherits (`src/libc/src/math.c`).


- [ ] [BUG][P1] Align the wasm and native coroutine completion polarity. A wasm task
  returning a non-zero, non-yield status REJECTS its completion future, so
  `join()` yields that negative status; `wasmos_native_coroutine_exit()` always
  RESOLVES, so `join()` yields 0 and the value lands in `out_result`. Same API
  name, opposite failure signalling.
- [ ] [BUG][P1] Guard group reuse and partial registration in the wasm coroutine
  runtime. `future_group` does not test `group->active` before overwriting the
  record (native does), orphaning continuations that still point at it; and a
  registration that fails part-way returns NULL with some continuations already
  linked and `active == false`, a half-built state the caller cannot detect
  (`src/libsys/wasm/coroutine_wasm.c`).
- [ ] [ENHANCEMENT][P2] Reconcile the remaining wasm/native `libsys` divergences:
  `intent_send` returns -1 on wasm but the raw `ipc_send` status on native (a
  caller testing `== -1` misses native failures); `event_loop_poll` never
  returns negative on wasm but returns -1 on native, discarding the count
  already dispatched; `HANDLER_MAX` is 16 vs 24; "no endpoint" is a negative
  value vs `0xFFFFFFFF`.
- [ ] [ENHANCEMENT][P2] Add a `wasmos_sys_event_loop_destroy`. `event_loop_init`
  creates a select set that is never released, so a transient loop leaks it
  (`src/libsys/wasm/include/wasmos/libsys.h`).
- [ ] [DOCS][P2] Correct `ipc_last_field` in `abi/hostcalls.yaml` (~line 132): it
  documents -1 for both "no message stored" and "field out of range". Both
  shims return `IPC_ERR_NOENT` (-4) for the former and `IPC_ERR_INVALID` (-1)
  only for the latter (`src/kernel/warp/link_ipc.cpp:209,236`,
  `src/kernel/wasm3/link_ipc.c:296,317`). The generated C header inherits the
  wrong text.
- [ ] [DOCS][P2] Document the argument layouts missing from `abi/opcodes.yaml`:
  `FONT_IPC_*` and `PCI_IPC_MSI_*` have none at all, unlike the vt/gfx
  families; `VT_IPC_WRITE_REQ`/`VT_IPC_SERIAL_INPUT_REQ` omit that `request_id`
  carries the sender's cached switch generation rather than a request id, and
  that a stale value silently drops the chunk; `NET_IPC_IFADDR_LIST` overloads
  `arg0` (the status slot) with the record count.
- [ ] [DOCS][P2] Correct `wasm_driver.h`'s claim that `wasm_driver_call_entry`
  returns -1 when `entry_argc` exceeds 4: the WARP backend does not check
  `argc` and silently drops the extras.

- [ ] [CLEANUP][P1] Retire the register/packed-args spawn and service-registration
  path in favour of the descriptor form, then delete it. Packing a name into
  `arg0..arg3` caps it at 16 characters, and packing spawn arguments into the four
  entry-arg registers caps those at four words -- limits that come from the
  transport, not from anything the system needs. The register form has already
  been half-abandoned: `pm_apply_entry_bindings` passes zeros in all four entry-arg
  registers and startup values travel in the spawn-info buffer instead, which is
  why the Rust and Go ports (still reading the registers) cannot obtain their PM
  endpoint. Sizing storage to the packed form is also what produced the
  service-table name truncation fixed in fa19006629.

  Callers to migrate to `SVC_IPC_REGISTER_DESC_REQ`: all four AssemblyScript
  drivers (`src/drivers/{serial,keyboard,rtc,mouse}/*.ts`),
  `src/services/net_stack/net_stack.c:1407`, and
  `src/libsys/native/zig/libsys_native.c:699`. Each needs an xfer buffer for the
  descriptor, which the AssemblyScript drivers do not currently acquire -- that is
  the bulk of the work. Then drop `SVC_IPC_REGISTER_REQ`,
  `pm_handle_service_register`, `pm_unpack_name_args`, the `char name[17]` locals,
  and the four `entry_argv` words from `wasmos_app_instance_t` /
  `wasm_driver_manifest_t` (which also removes the fixed `args[4]` marshalling
  limit in the wasm3 backend).

  The container half of the entry-argument mechanism is gone: the manifest key, the
  packer flag, the header count, the record section and the parser's walk over it
  no longer exist, and `wasmos_app_desc_t` carries `reserved[4]` in their place.
  **The guest-arity half is now gone too.** Every entry point takes no arguments:
  all five `wasmos_main` ports, the 19 wasm `initialize` entries, the two wasm
  libsys async shims, and -- behind native ABI 14 -- the four native entries,
  where `driver_api` is the only surviving parameter. `pm_apply_entry_bindings`
  sets `entry_argc = 0` and `native_driver.c` calls `entry(&api)`. Verified on
  BOTH runtimes, which matters here: `m3_Call` validates the count, so wasm3 is
  the arm that can actually fail, while the WARP backend does not check `argc`.

  What remains is inert storage: the `entry_arg0..3` words in `pm_app_state_t`,
  `entry_argv`/`entry_argc` in `wasm_driver_manifest_t` and
  `wasmos_app_instance_t`, and the fixed `args[4]` marshalling in the wasm3
  backend. Nothing reads them now that `argc` is 0, so removing them is
  mechanical rather than a flag day.

- [ ] [ENHANCEMENT][P3] Decide what the generated cause-chain helpers are for, or
  drop them. `wrap`/`unwrap`/`root`/`is`/`as` and the 8-byte frame / 40-byte error
  object are generated in all five languages and have **zero call sites**, because
  an IPC reply's `arg0..arg3` fits only two frames -- so a chain cannot cross the
  boundary the error model exists to serve. Either give them a transport (an error
  object in a transfer buffer, say) and convert real call sites, or remove the
  generators and keep the packed `(domain, code)` axis alone.

- [ ] [ENHANCEMENT][P3] Let a device-manager rule express alternatives, so one
  driver does not need N near-identical lines. `virtio_rng` has two rules solely
  because virtio exposes a transitional (0x1005) and a modern (0x1044) device ID
  for the same function, and the grammar has no OR. A list value
  (`ATTR{device}=="0x1005|0x1044"`) would collapse them.

- [ ] [ENHANCEMENT][P3] Rule matching cannot express "subclass is 0xFF", because
  `MATCH_ANY_U8` is 0xFF and reads as the wildcard. `virtio-rng` presents PCI
  class 0x00 / subclass 0xFF and is matched on vendor/device instead, with a
  comment in `default.rules` explaining the workaround. A separate
  present/absent flag per field would remove the collision; the same convention
  makes a real class or vendor of 0xFF/0xFFFF inexpressible.

- [ ] [CLEANUP][P2] Generate the POSIX libc constants; they are hand-copied into
  four languages today. `abi/constants.yaml` and `gen_abi_constants.py` now exist,
  so this is adopting a generator rather than building one.

  `O_RDONLY`, `O_WRONLY`, `O_CREAT`, `O_TRUNC`, `O_APPEND` (`libc/include/fcntl.h`),
  `SEEK_SET`, `SEEK_CUR`, `SEEK_END` (`unistd.h`) and `S_IFDIR`, `S_IFREG`
  (`sys/stat.h`) are each re-declared in `src/libc/rust/wasmos.rs`,
  `src/libc/zig/wasmos.zig` and the AssemblyScript runtime. The copies are
  byte-identical down to their comments ("Open flags, POSIX-valued. Bit 0 is the
  access mode..." appears verbatim in the Rust and Zig files), which is what makes
  drift a matter of time rather than a risk: nothing detects it. They cross a
  boundary in both directions -- the flags go to the FS service, the `S_IF*` bits
  come back in a stat reply -- so they are ABI, not a per-language convenience.
  Phase 3b deferred these deliberately ("can adopt the generated files
  incrementally"); the value generator is what was missing.

- [ ] [CLEANUP][P2] Generate the gfx protocol values, and move the gfx/fb opcodes
  to `abi/opcodes.yaml` where they belong. `libc/include/wasmos/gfx_ipc.h` holds
  30 hand-written constants of two different kinds, and the split matters:

  Message opcodes -- `FB_IPC_GET_INFO` (0x0100) through `FB_IPC_QUERY_MODES`
  (0x0107) -- are `ipc_message_t.type` values and belong in `opcodes.yaml`, which
  already models fb/gfx as subsystems.

  Everything else is a value a peer interprets and belongs in `constants.yaml`:
  `GFX_EVENT_*` (8 event codes), `GFX_POINTER_BUTTON_*` (3),
  `GFX_POINTER_GESTURE_*` (7), and the `FB_IPC_ABI_MAGIC`/`_VERSION` +
  `GFX_IPC_ABI_MAGIC`/`_VERSION` handshake pairs. Five of them
  (`GFX_EVENT_KEY`, `_POINTER`, `_CLOSE_REQUEST`, `GFX_IPC_ABI_MAGIC`,
  `_VERSION`) are already hand-declared in Rust, so the duplication has started.
  A gfx app in any language has to name an event code to dispatch on it.

- [ ] [CLEANUP][P3] Generate the remaining cross-service values in
  `wasmos_driver_abi.h`. That header exists to be shared, so a value in it is
  boundary-crossing by construction; 60 are still hand-written. The ones that
  clearly qualify:

  Enum-like alternatives a peer switches on -- `PROC_STATUS_*` (3),
  `PROC_MODULE_SOURCE_INITFS`/`_FS`, `WASMOS_EXEC_MATCH_*` (6 node kinds),
  `WASMOS_BROKER_PLAN_KIND_*` (2), `SVC_CLASS_EVENT_ADD`/`_REMOVE`,
  `FSMGR_BACKEND_BLOCK`/`_PSEUDO`, `VT_INPUT_MODE_*`.

  Descriptor versions both sides check -- `WASMOS_SVC_REGISTER_DESC_VERSION`,
  `WASMOS_MODULE_META_DESC_VERSION`, `WASMOS_PCI_DEVICE_DESC_VERSION`,
  `WASMOS_BROKER_SPAWN_PLAN_VERSION`, and the two register-desc versions.

  Capacities both sides size buffers from -- `WASMOS_SVC_NAME_MAX`,
  `WASMOS_SVC_CLASS_MAX`, `WASMOS_SUBSYSTEM_TAG_LEN`,
  `WASMOS_EXEC_HANDLER_NAME_LEN`, `WASMOS_IO_RANGE_LIMIT`,
  `WASMOS_MODULE_META_MAX_REGIONS`, `WASMOS_PCI_BAR_COUNT`,
  `HRNG_MAX_BYTES_PER_REQ`, `WASMOS_BLOCK_ZC_*`.

  `WASMOS_IPC_MSI_EVENT_TYPE` (0xFF01) is NOT one of these -- it is a message
  type and is already tracked for `opcodes.yaml` with `IPC_IRQ_EVENT_TYPE`.
  Struct layouts stay hand-written; layout is not what the constant IDL
  expresses.

- [ ] [CLEANUP][P3] Generate the capability-grant flags and font ids.
  `WASMOS_BUFFER_GRANT_READ`/`_WRITE` (`libc/include/wasmos/api.h`) are passed by
  every app that lends a buffer and are already duplicated into AssemblyScript.
  `FONT_ID_ROBOTO`/`_ROBOTO_MONO`/`_NOTO_SERIF` (`font_ipc.h`) are picked by any
  client asking for text. Both are small, and both are values a non-C client
  cannot currently name.

## Filesystems and Storage

- [ ] [BUG][P1] `FS_IPC_READ_PATH_REQ` reads at most one transfer buffer (2 MiB)
  or the client's smaller capacity, and fs-manager reports a longer file as a
  successful read of its first bytes. The process manager hit it first: a
  package over 2 MiB (Doom with AOT code for both architectures) arrived
  truncated and failed to parse as `rc=-1000`. The PM now reads packages with a
  deferred STAT/OPEN/READ chain (docs/architecture/09, "Deferred Path Reads",
  `tests/test_spawn_large_module.py`); every other caller still silently
  truncates:
  - device-manager's boot rules (`device_manager.c`, deferred) and its
    `wasmos_sys_fs_read_path` call (blocking);
  - net-stack, two reads (`net_stack.c`);
  - vt's keymap (`vt_main.c`);
  - font-service no longer: it reads each font with STAT, OPEN, READs and
    CLOSE as intents on its event loop, into a buffer sized from the STAT
    (`tests/test_font_service_large_font.py`).

  Give libsys one asynchronous whole-file read on the existing
  `wasmos_sys_wasm_fs_open/stat/read/close_async` futures (with its Zig wrapper),
  move the callers to it, then retire `FS_IPC_READ_PATH_REQ`, fs-manager's three
  `FSMGR_STEP_READ_PATH_*` steps and the blocking `wasmos_sys_fs_read_path`.

- [ ] [BUG][P1] A command the CLI resolved seconds ago stops resolving, and the
  open() behind the lookup fails transiently for a reason nothing records.

  CI run 39154123903 failed `test_write_then_read_round_trips_a_sector` on BOTH
  runtimes. In the wasm3 session `blkinfo` had just produced nine lines of
  output; the next two invocations answered `no such command found`. The boot
  was healthy by every other measure -- `[fat] fs.backend registered
  mount=/boot`, the VT loaded a keymap from `/boot/system/keymaps/`, no panic,
  no reset.

  `cli_resolve_exec_path` probes each $PATH entry and the cwd fallback, so the
  failure is one of those probes returning something other than FS_NOT_FOUND.
  Until abf6e653 every cause printed the same sentence, which is why two
  triages went looking for an unmounted `/boot` that was mounted. The probe now
  prints `could not look up <cmd>: <domain>/<code>`, so the NEXT capture names
  the reason -- which is the point of that commit, not a fix for this entry.

  Suspects worth ruling out when the code arrives, in order: `FS_BUSY` (the
  backend has no free op-context slot, and this reproduces under SMP load with
  the net stack and gfx running), `FS_NO_FD` (the open-file table is full --
  note that `fopen` also fails with a full 8-entry FILE stream table, which the
  probe no longer touches), and `FS_NOT_READY`. If it is `FS_BUSY`, the defect
  is that a retryable status is terminal at every caller, not just this one.

  Do NOT re-open this as a mount bug without a log that shows `/boot` failing
  to mount. That claim has been wrong twice.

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

- [ ] [ENHANCEMENT][P2] Make `scripts/make_wasmos_app.c` refuse an entry export
  whose arity is not zero. A path-spawned entry is called with argc 0, so a
  module declaring parameters is not startable -- under wasm3 it dies at the call
  with "argument count mismatch" before its first line of output, and under WARP
  it runs by accident. The packer already reads the module and knows the entry
  name from the manifest; checking the signature turns a runtime failure that
  reads as a spawn problem into a build error naming the function.

- [ ] [ENHANCEMENT][P2] Give a guest a way to reach truncation at an arbitrary
  size. `wfs_truncate_task` now shrinks a tree-mapped object to a size INSIDE a
  block and promotes an inline object a grow takes past `WFS_INLINE_DATA_MAX`,
  but no guest API reaches either: the libc has no `ftruncate`, so `O_TRUNC` is
  the only route and it always truncates to zero, which is block aligned and
  never grows. Both paths are covered by the host suites
  (`tests/unit/test_wfs_truncate.c`) and by nothing end to end. Adding
  `ftruncate` means a host call plus the libc and libsys wrappers kept in sync
  across the runtime-specific variants, then a case in
  `examples/c/wfs_write_smoke`.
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
- [ ] [BUG][P2] The `fs.backend` class instance encodes (kind, unit) and not the
  BLOCK BACKEND, so two volumes whose units collide across backends -- ATA unit
  2 and a virtio-blk device at slot 0 function 2 -- derive one instance. The
  second registration is refused and its mount never appears. This is the defect
  the retired `block` NAME had, one layer up: a disk is (backend, unit), so the
  instance has to carry the backend. Fixing it widens the encoding, which
  fs-manager and `fs_fat` decode too (`src/drivers/fs/wfs/fs_wfs.c`).

  Carrying the backend is NOT sufficient on its own. A partition reports the same
  backend AND the same unit as the disk beneath it (see the `SUBSYSTEM=="partition"`
  note in `scripts/system/devmgr/rules/default.<arch>.rules`), so a whole-disk backend and
  a partition backend on that disk still derive one instance under the widened
  encoding. The instance has to be derived from the block device's CANONICAL ID --
  which already distinguishes `block:ata:1` from `block:ata:1p1` and is what
  `wasmos_block_fingerprint` hashes for the `block` and `volume` classes -- rather
  than from any (backend, unit) pair. Not reachable today: the mounted volumes are
  units 0, 1, 2 and 48.
- [ ] [FEATURE][P3] Symlinks (spec §20). Nothing creates or resolves one:
  `WFS_TYPE_SYMLINK` is defined by the format and used by no code. The format
  stores a short target inline in the object record, so this is a namespace
  operation plus resolution in the path walker, not a layout change.
- [ ] [FEATURE][P3] Hard links (spec §19). `link_count` is maintained correctly
  -- created, incremented on a directory's `..`, decremented on unlink, and
  checked by fsck -- but nothing can create a SECOND name for one object, so the
  count never exceeds what a single link plus `.`/`..` implies. Wants an FS
  operation and an opcode; deletion already does the right thing once one
  exists.
- [ ] [ENHANCEMENT][P3] WFS timestamps are whatever the caller passes, and the
  driver passes nothing: `atime`/`mtime`/`ctime`/`btime` are written from a
  `now_ns` that is zero outside the host tools, so every object on a
  guest-written volume carries the epoch. The RTC service is the source
  (`src/drivers/fs/wfs/wfs_types.h`); it needs a driver-side clock read that
  does not cost an IPC round trip per metadata write.
- [ ] [ENHANCEMENT][P3] Record `WFS_STATE_ERROR` when an ORDINARY operation
  finds a bad checksum -- an object record, a directory tail, an extent node.
  Only a failed journal replay records it today; every other inconsistency
  reaches the caller as `WASMOS_ERR_FS_CHECKSUM` and leaves the volume writable,
  so the next mount sees nothing wrong. Needs a write from paths that are
  otherwise read-only, and a policy decision this has not made: whether one bad
  record should cost the whole volume its writability, as ext4's
  `errors=remount-ro` does (`src/drivers/fs/wfs/wfs_sync.h`).
- [ ] [ENHANCEMENT][P4] A full-block overwrite still reads the block first. The
  read is pure cost when every byte is about to be replaced, exactly as it is
  for a freshly allocated block, which already skips it
  (`src/drivers/fs/wfs/wfs_write.c`).
- [x] [ENHANCEMENT][P3] WFS mount rules named a disk and a unit
  (`DRIVER=="ata", ATTR{unit}=="2"`, `DRIVER=="virtio-blk", ATTR{unit}=="48"`),
  which is what Phase 3 set out to retire. Both now match
  `SUBSYSTEM=="volume"` on fstype and uuid and differ only in identity.

- [ ] [ENHANCEMENT][P2] Batch several WFS metadata operations into one journal
  transaction. The driver retires each transaction before the next begins
  (`wfs_journal_t`), so every metadata write pays a full descriptor, commit and
  checkpoint round trip, and the log's tail never leaves its first block. Lazy
  checkpointing would amortise that, and is what makes a CHAIN of live
  transactions possible -- which in turn needs §21's three separate passes in
  `wfs_recover.c`, since a later transaction's revoke bars an earlier one's image
  and the revoke table must be complete before any image is applied. Recovery
  refuses a chain today rather than half-applying one, so the two land together.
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

- [ ] [ENHANCEMENT][P3] Claim the FAT volumes too. `fs_fat` mounts `/boot` and
  `/user` without claiming them, so a tool consulting the flag sees them as idle.
  Nothing consults it for FAT today -- there is no `fsck.fat` -- which is why this
  is an enhancement and not a bug, but the flag means "a filesystem service holds
  this" and for two of the three mounts it currently does not.

- [ ] [ENHANCEMENT][P3] A guest formatter must consult the claim. `mkfs_wfs` is a
  HOST tool that writes an image file, so the sharper half of §5 -- refusing to
  format a mounted volume -- has no call site yet. Whoever adds a guest `mkfs.wfs`
  owes it the same check `fsck.wfs` makes.

- [ ] [ENHANCEMENT][P2] A block WRITE cannot be a DMA transfer anywhere in the
  stack, so every write moves one block-buffer's worth per round trip. READS
  already take the fast path: fs-wfs and fs-fat reborrow the client's transfer
  buffer to the block server, and ATA and virtio-blk land up to 64 KiB
  (`WASMOS_BLOCK_ZC_MAX_SECTORS`) there by DMA in one request
  (docs/architecture/12-dma-transfers.md, "Disk read straight into the app's
  buffer"). The write direction needs the mirror image in all four layers:

  - `src/drivers/block/virtio_blk/virtio_blk.zig` refuses `BLOCK_DST_XFER_BUFFER`
    outright when `is_write`. It needs to map the borrow `DMA_DIR_TO_DEVICE`
    (the request's `dst_*` fields name the SOURCE on a write) and accept up to
    `WASMOS_BLOCK_ZC_MAX_SECTORS`, cut to `size_max` as reads are.
  - `src/drivers/block/ata/ata.c` serves only `BLOCK_DST_BLOCK_BUFFER` for a write
    and says why in a TODO: `WASMOS_DMA_DIR_TO_DEVICE` is what `ata_dma_prepare`
    still denies, and the transfer is `ata_write_lba28`, i.e. PIO. It needs a
    bus-master `WRITE_DMA` counterpart to `ata_read_lba28_dma` (same PRD
    table, direction bit cleared) and a transfer-buffer source.
  - fs-wfs (`src/drivers/fs/wfs/fs_wfs.c`, `wfs_do_write`) copies the client's
    bytes out in 4 KiB pieces (`WFS_WRITE_STAGE`) and writes one block per
    request through the block buffer. The journal holds METADATA only (WFS
    spec §14, §17: ordered mode); file data goes straight to its blocks,
    BEFORE the transaction commits, so an extent never names a block whose
    contents were not written (`wfs_write.c:329`). Whole-block data runs can
    therefore be one request each with the client's buffer reborrowed READ to
    the block server -- the mirror of `wfs_block_direct_arm` -- provided each
    direct write has COMPLETED before the transaction's journal writes and
    barrier are issued; that ordering must be tested, not assumed. Partial
    blocks keep the read-modify-write through the block buffer.
  - fs-fat (`src/drivers/fs/fat/fat_file.c`, `fat_op_write`) is the slowest:
    one 512-byte SECTOR per request (`fat_block_write`,
    `sector_count = 1`), staged through a stack buffer and the block buffer.
    Whole sectors within a cluster should be one request from the client's
    buffer, as `fat_read_direct_run` already does for reads.

  The consequence is measurable rather than theoretical: `mkfs.wfs` writing every
  block of a 16 MiB volume takes 110s for 4096 requests, about 27ms each, and a
  disk of any real size is unusable that way.

  Order: the block servers first (virtio-blk is the smaller change, ATA needs
  `WRITE_DMA`), then the two filesystems. A filesystem must keep its staged
  path for a server that refuses the source, as fs-wfs's read does
  (`WFS_READ_PC_DIRECT_DONE`); fs-fat's READ lacks that fallback too (TODO in
  `fat_file.c`), and both directions should get it in the same change. Tests:
  extend `tests/unit/test_wfs_read_direct.c`'s fake server and
  `tests/unit/test_fat_block.c` to count write requests per run, red first.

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

- [ ] [BUG][P3] `block_device_record_t.active_service` and the volume record's
  are never set. Nothing assigns either a non-zero value -- `rule_spawn_complete`
  marks the RULE spawned, not the record -- so both read as "no filesystem" for
  every device, mounted or not. Setting one on mount alone would be worse than
  leaving it: the device manager is never told about an unmount, so the flag
  would latch and no device mounted once could be retired for the rest of the
  boot. Fixing it needs a mount/unmount notification this service does not get,
  which is the same missing notification the fs-manager client-state leak waits
  on. FIXME at both fields.

  `VOLUME_IPC_RESCAN_REQ` re-probes a device and updates its volume in
  place, which covers a disk that gained or changed a filesystem. It cannot cover
  a disk that gained a PARTITION TABLE, because the volume on the whole device
  should then stop existing -- and retiring one means unregistering it from the
  `block`/`volume` class and telling the device manager, neither of which has an
  unregister path. The same gap stops the partition manager retiring a disk's
  partitions (`handleClassEvent`, where REMOVE is deliberately not acted on).

  This is the prerequisite for `fdisk`: writing a table over a disk that already
  had one must republish the partitions that changed and retire the ones that
  went. All three parts have landed -- the class unregister, the devmgr
  unpublish, and the partition-manager rescan built on both -- so `fdisk` has
  only to write a table and send `PARTITION_IPC_RESCAN_REQ`, which is what
  `partprobe` does on its own.

- [ ] [BUG][P2] A rescan's mount check is a snapshot, not a reservation. The
  partition manager asks fs-manager what is mounted and then proceeds to change
  the partition, and a mount landing between the two is accepted: fs-manager has
  no notion of a change in progress, so the partition can be retired or moved
  under a filesystem that mounted a moment after the check passed. Closing it
  needs a reservation fs-manager honours -- a mount refused, or deferred, while
  a retirement holds the device -- plus a release when the change completes or
  is abandoned. Narrow in practice today, because nothing mounts a partition
  except a devmgr rule or an explicit `mount`, and a rescan is a deliberate act;
  it stops being narrow the moment a rule can fire on a partition a rescan just
  published.

- [ ] [BUG][P3] `[volume-manager] prefix read failed on <device>` leaves a
  device with NO volume for the rest of the boot. Seen on CI for a virtio-blk
  partition that had probed cleanly on the previous boot of the same image, so
  it is a transient read rather than a property of the medium -- and a probe
  happens once, when the device arrives under the `block` class, so nothing
  retries. Everything that reads the volume layer then describes that device as
  having no filesystem: `volinfo` omits it, every `SUBSYSTEM=="volume"` rule
  misses it, and the CLAIM has nothing to attach to. A bounded retry on the
  prefix read would cover it; so would re-probing on the first failure of any
  later read against the device.

- [ ] [BUG][P2] Retiring a partition leaves its VOLUME published.
  `volume_manager.handleClassEvent` ignores `SVC_CLASS_EVENT_REMOVE`, so a
  partition withdrawn from the `block` class keeps its volume record, its
  `volume` class registration and its entry in the device manager's volume
  inventory. `volinfo` goes on advertising a volume whose backing device no
  longer answers, and recreating the same partition is then skipped by
  `volumeKnown`, so the stale filesystem metadata survives the next rescan too.
  This is the exact failure the partition manager's own retirement order exists
  to avoid -- retiring from one view and not the other -- one layer up. The fix
  is the same two-stage withdrawal the partition manager now runs
  (`DEVMGR_UNPUBLISH_VOLUME` then `SVC_IPC_UNREGISTER_CLASS_REQ`), driven from
  the REMOVE event.

- [ ] [ENHANCEMENT][P3] A rescan drops an addition it has no slot for instead of
  retrying it. New partitions are published during the diff, while the
  retirements that would free their slots are still in flight -- so replacing
  every slot of a full `g_parts` fails the additions, and only the retirements
  take. The rescan reports the count in `PARTITION_IPC_RESP.arg2` rather than
  claiming success, but the partitions are simply missing until something asks
  for another rescan. Holding pending additions until the retirements settle
  would close it.

- [ ] [TEST][P3] Nothing covers a MOUNTED partition refusing to move. The
  refusal is implemented -- a window change is gated on the same claim check as
  a retirement, because `handleTransfer` rebases every transfer onto the window
  -- and the retirement half of it is covered by
  `tests/test_partition_rescan.py`. Reaching the move half needs a guest that
  can write a MODIFIED partition table, which is `fdisk`; `make_gpt_image.py` is
  a host script and `mkfs.wfs` can only destroy a table, not edit one. The
  reconcile diff's own classification of a move IS host-tested
  (`test_partition_reconcile.zig`), so what is untested is the gate, not the
  decision.

- [ ] [BUG][P3] A retirement whose reply never arrives strands its rescan.
  A `Retire` slot advances through `VOLUME_IPC_IDENTIFY_REQ`,
  `DEVMGR_UNPUBLISH_BLOCK_DEVICE` and `SVC_IPC_UNREGISTER_CLASS_REQ`, and is
  released only by a reply to one of them. A peer that dies between a send and
  its reply leaves the slot occupied -- so that partition can never be retired
  again, since `rescanDisk` skips a partition already being withdrawn -- and
  leaves `Rescan.settled` short of `scheduled`, so the rescan is never answered
  and `partprobe` waits forever. The claim stage makes it worse than one stuck
  retirement: claim checks run one at a time, so a reply lost there stalls every
  other retirement queued behind it. There is no timer in this driver to expire
  one on, which is the whole of why it is not already handled: the fix needs
  either a deadline source or a liveness signal for the peer, and inventing a
  retry without one would resend a withdrawal that may have succeeded.

- [ ] [ENHANCEMENT][P4] `VOLUME_IPC_IDENTIFY_REQ` writes its descriptor at
  offset 0 of the buffer it is handed and takes no offset, unlike every other
  descriptor-returning opcode in the tree. That is what forces the partition
  manager to run its claim checks ONE at a time: two in flight would both read
  whichever answer landed last. A `arg2 = byte_offset` would let a caller slot
  them, at the cost of a meaning for an argument that is currently ignored --
  so it is an ABI change, small but not free, and the serialization costs
  nothing a rescan notices today.

- [ ] [ENHANCEMENT][P3] `fdisk`. Everything underneath it has landed: a table
  can be read (`partition_table.zig`), a disk can be written through the `block`
  class, and a rewritten table can be reconciled against the devices already
  published (`PARTITION_IPC_RESCAN_REQ`, which `partprobe` sends on its own).
  What remains is the tool: parse a table, edit it, write it back, and send the
  rescan. The GPT writer in `scripts/make_gpt_image.py` is the reference for the
  bytes, and is deliberately not shared -- it is a host script with no bearing
  on what a guest may link.

- [ ] [ENHANCEMENT][P3] `mkfs.wfs` as a guest utility. The formatter's library
  half is ready for one: `wfs_mkfs_plan_tree` settles the layout and the tree
  without writing, and `wfs_mkfs_block_at` serializes any single block purely, so
  a guest can await a BLOCK write between blocks instead of holding the
  synchronous sink. What remains is the utility itself -- resolving a volume id,
  granting a transfer buffer, the write loop, and the claim check above. An
  EMPTY volume needs only the write side, because the read callback is reachable
  only through entries.

- [ ] [ENHANCEMENT][P4] A claim does not catch the overlap it looks like it
  should: a disk and its partitions are distinct volumes, so claiming one does not
  mark the others. Today that is prevented by suppressing the whole-disk volume of
  a partitioned disk, not by the claim.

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

- [ ] [BUG][P3] The SMP scheduler stress test can panic with a corrupted
  dispatch context. Seen twice on CI, on both SMP configs:

      wasm3_smp  vector=6 (#UD)  rip=ffffffff80000507  pid=13 name=smp-stress
      warp_smp   vector=14 (#PF) rip=ffffffff80000507  cr2=ffffffffff802312

  Both RIPs are KERNEL_HIGHER_HALF_BASE plus a tiny offset -- a small integer
  used as an address and OR'd with the base -- and both backtraces sit in
  `process_schedule_once`. So a thread is dispatched onto a corrupted context
  rather than faulting on a bad access. The tree already counts the neighbouring
  hazards (`enqueue non-ready`, `double-link`, `dispatch-left-stranded`).

  EXPOSED, and probably not caused, by making `process_notify_ready` broadcast on
  a scheduler event: that put cross-CPU wake traffic on a path every service
  touches during boot, and both SMP configs went from green on every push to
  failing roughly one run in two. Reverting to a bounded park removed the
  failures. The wake path took `ev->lock` before the run-queue lock, which is the
  order every other event user follows, so it introduced no new inversion --
  which is what makes exposure the better reading.

  Not reproducible here: six local runs before the revert and one after all
  passed, and Apple Silicon cannot host MTTCG x86, where every memory-ordering
  race in this tree has lived. Needs a Linux x86 `-smp 4` soak with the broadcast
  restored to decide it.

- [ ] [ENHANCEMENT][P4] `fat_mount_t.boot_lba` is always 0 now that no mount
  starts from a partition table, but it is still added into every FAT, root-dir
  and FSInfo LBA. Removing it simplifies that arithmetic. `is_partition` survives
  on the same terms -- kept for diagnostics, decisive for nothing.
  Not "every op is PIO", which this entry used to claim: the zero-copy READ path
  already does real bus-master DMA. `BLOCK_IPC_READ_ZC_REQ` carries the client's
  borrow, `ata_read_zc_dma` maps it with `dma_map_borrow`
  (`WASMOS_DMA_DIR_FROM_DEVICE`), programs `ATA_BM_CMD_START` over a PRDT, then
  syncs and unmaps — the driver logs "bus-master DMA active" and "zero-copy reads:
  direct DMA into client buffer" on a normal boot. What is missing is that path
  for writes (`TODO(zero-copy writes)` in the same file) and for the generic
  prepare/finish hook above.
- [ ] [FEATURE][P2] Complete initfs zero-copy mapping with an explicit entry-offset ABI and
  correct revoke/lifetime behavior (still copy-based today).
- [ ] [ENHANCEMENT][P2] Refetch fs-manager boot metadata out-of-band (push/idle-step) to remove
  the nested synchronous `DEVMGR_QUERY_MOUNT_REQ` deadlock hazard during
  class discovery (`src/services/fs_manager/fs_manager.c:608`).
- [ ] [TEST][P2] Expand FAT coverage deliberately: FAT32 update modes and behavioral tests
  for each added contract.
- [ ] [FEATURE][P2] Evaluate additional filesystems and dynamic mount lifecycle only after the
  existing VFS/backends have clear mount, ownership, and recovery semantics.
- [ ] [ENHANCEMENT][P3] Widen file offsets past 2 GiB across the FS ABI. `lseek`
  refuses any offset outside `INT32_MIN..INT32_MAX`
  (`src/libc/src/unistd.c:370-380`) and `stat` carries size as `int32_t`, so a
  file above 2 GiB is unobservable to an application regardless of what the
  backend holds. IPC carries four 32-bit arguments, so widening means either a
  lo/hi split (as the RTC opcodes already do for time) or a request struct
  staged in a transfer buffer. Blocks no current backend — FAT12/16 cannot reach
  the ceiling — but it caps any format that can, including the WFS proposal
  (`docs/WFS_WASMOS_FILE_SYSTEM.md`, section 22).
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

- [ ] [FEATURE][P3] Widen the orderly shutdown beyond WFS. The mechanism is in
  place -- `WASMOS_IPC_SHUTDOWN_REQ` / `_DONE`, the process manager's sequence in
  `[deps]` order, the halt/reboot host calls in both runtimes -- and
  `fs-wfs` uses it to record `WFS_STATE_CLEAN`. What remains is other
  participants declaring `WASMOS_SVC_FLAG_WANTS_SHUTDOWN` when they gain state
  worth flushing: `fs-fat`'s dirty sectors and FSInfo free count are the known
  case. Nothing needs it today, which is why this sits low.

  The flag is opt-IN because the sequence is sequential -- a participant may need
  the services beneath it while it quiesces -- so a participant with nothing to
  persist would spend its deadline saying so. With ~29 registered services and
  one shared async runner (`virtio_blk` alone), notifying every one of them would
  have added roughly a minute to every halt.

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
- [ ] [BUG][P2] `run-qemu-test` flakes roughly 1 run in 3 on the WARP build, in
  TWO distinct shapes. Both were seen while landing WFS work that reaches no boot
  artifact (no app target, no manifest, no device-manager rule, absent from
  `build/esp`), so neither is attributed to it.

  Shape 1: `FAIL: calculator did not fully initialise`. The guest prints
  `[calculator] start` and the harness times out before `[calculator] ready`.

  Shape 2: no `FAIL:` line at all and no `halt`. The guest reaches
  `[calculator] ready` and the harness's typed `halt` never takes effect, so it
  times out with the log ending mid-session. This is the serial-input path, the
  same family as the drain-and-discard bug fixed in 24afe3fc4c.

  Everything earlier in the boot — script broker, gfx smoke, compositor
  handshake, CLI banner — is identical in passing and failing logs for both.
  Capture a failing run with the FULL log (a `tail` loses the signal, which cost
  two runs to learn), and check whether the harness deadlines are simply too
  tight under MTTCG before treating either as a guest bug.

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
- [ ] [ENHANCEMENT][P3] Widen the block layer's 32-bit LBA. `fat_block_t` carries
  `uint32_t wait_lba` / `loaded_lba` with a `0xFFFFFFFF` sentinel
  (`src/drivers/fs/fat/fat_block.h`) and `BLOCK_IPC_READ_ZC_REQ` already spends
  all four IPC arguments, so a 64-bit LBA needs a new opcode shape. At 512-byte
  sectors the current ceiling is 2 TiB.


- [ ] [TEST][P2] Mount a volume whose `bytes_per_sector` is not 512. The block
  layer now transfers `blk->sector_bytes`, set from the BPB at mount and refused
  unless it is a 512-multiple within `FAT_MAX_SECTOR_BYTES`, so the FAT and
  directory code no longer parses past what was staged. No fixture exercises it:
  both `newfs_msdos` and `mkfs.vfat` default to 512, and the host harnesses
  address their RAM images in 512-byte units. Needs a formatter invocation with
  an explicit sector size plus a harness that reads its own geometry.

- [ ] [ENHANCEMENT][P3] Let a slot run longer than one cluster span a GROWN
  directory. `fat_find_free_dir_slots` refuses `WASMOS_ERR_FS_NO_SPACE` when
  `needed` exceeds one cluster's entries and the directory had to grow, rather
  than appending a second cluster and running the LFN chain across both.

  Deliberately not fixed. It is unreachable -- `FAT_LFN_MAX` (255 characters)
  needs at most 21 entries and the smallest cluster this driver mounts holds 16,
  so it takes a name over ~200 characters on a 512-byte single-sector cluster --
  and an attempt at it added a second growth pass reachable by a `goto` INTO a
  switch-based coroutine body, jumping across resume points. That is more risk
  to a working allocation path than the case is worth. A free run that spans
  clusters is already handled when the clusters exist; only the
  append-two-at-once case is missing.



## Device Drivers and Input

Source: `architecture/16-device-manager-and-bus-enumeration.md`,
`architecture/17-console-io-and-character-device.md`, and
`architecture/21-virtual-input-testing-via-virtio-serial.md`.

- [ ] [FEATURE][P2] Implement virtio-serial queue setup plus data/control-plane byte-stream
  IPC; discovery/register access alone cannot transport host data
  (`src/drivers/char/virtio_serial/virtio_serial.c:160` `TODO(virtio-serial-transport)`).
- [ ] [FEATURE][P2] Build the `virt-input` service and host bridge after virtio-serial data
  transport exists; inject keyboard/mouse events through the normal compositor
  IPC path and add sequential QEMU UI automation tests (no source exists yet;
  `architecture/21`).
- [ ] [FEATURE][P2] Wire parsed device-manager rules into runtime bind/unbind/mount policy;
  spawn already works but the rule actions are still informational
  (`src/services/device_manager/device_manager.c:127`).
- [ ] [ENHANCEMENT][P2] Split a dedicated `irq.configure` capability from `irq.route` for
  level/active-low configuration (`src/services/pci_bus/linker.metadata:25`;
  kernel side `src/kernel/warp/link.cpp:2414`).
- [ ] [ENHANCEMENT][P2] Preserve each driver module's declared IRQ capability mask in
  device-manager metadata instead of granting the fixed IRQ 14/15 pair.
- [ ] [CLEANUP][P3] Remove the now-dead DMA-window defaulting in the individual
  `PROC_IPC_SPAWN_*_CAPS` handlers (`process_manager_spawn.c`); DMA windows are
  now installed from the driver's `dma.buffer` manifest capability
  (`capability_grant_name`), not the spawner.
- [ ] [CLEANUP][P3] Consolidate the per-file `#define PAGE_SIZE 0x1000` copies
  (physmem.c/process.c/memory.c/native_driver.c/capability.c/…) into one shared
  header.
- [ ] [ENHANCEMENT][P2] Replace the fixed `DEVMGR_RULE_TEXT_CAP` rules-file read buffer (now 16384)
  with an `FS_IPC_STAT_REQ`-sized (or streaming/chunked) read so the rules file
  has no size limit. A longer file is cut at its last whole line and the loss is
  logged (`[device-manager] <path> exceeds ...`), but its trailing rules are not
  loaded.
- [ ] [FEATURE][P2] Add hotplug/event publication and future bus providers (USB/virtual)
  through the normalized device-record contract.


- [ ] [BUG][P1] Correct 12-hour RTC decoding. The noon and midnight hours are off by 12 in
  both the BCD and binary branches; unreached while register B reports 24-hour
  mode (`src/drivers/rtc/cmos/cmos.ts:133` `FIXME`).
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

- [ ] [BUG][P2] net-stack intermittently never seeds its TLS entropy:
  `test_net_stack_https_e2e` failed on CI (`networking`, x86_64_warp_smp, PR
  #130 run 47625963559 attempt 1; also on main `cc190b194`) waiting 60 s for
  `[net-stack] tls: entropy seeded`. Not reproduced locally (12 solo runs, 3
  full networking-battery runs on x86_64 warp_smp, all green), and the test did
  not record its serial output, so the failing boot is unseen; its failure
  message now carries the entropy-device lines and the serial tail. Two paths
  in `net_stack.c` never retry and would match: an hrng class lookup whose
  reply never arrives leaves `g_hrng_lookup_pending` set, and a
  `wasmos_sys_native_random_bytes_async` fill whose reply never arrives (the
  hrng driver ending mid-request) leaves `g_hrng_request.buffer_id` set --
  `net_stack_try_seed_random` returns early on either, forever.
- [ ] [ENHANCEMENT][P2] Harden TCP timeout/retransmit and the close path: drive
  `sys_check_timeouts()` from a dedicated timer source rather than only the idle
  loop, with retransmit/close e2e tests (`src/services/net_stack/net_stack.c:2646`;
  STATUS `Current Gaps`).
- [ ] [FEATURE][P2] Add IPv6 / NDP / ICMPv6 / dual-stack, multiple addresses per interface,
  and isolated multi-stack instances (`src/services/net_stack/lwipopts.h:41`
  `LWIP_IPV6 0`).
- [ ] [FEATURE][P2] Validate TLS certificate dates: wire an RTC time source into mbedTLS
  (`MBEDTLS_HAVE_TIME`/`HAVE_TIME_DATE`) so validity windows are checked.
- [ ] [ENHANCEMENT][P2] Harden TLS/large-transfer RX-ring backpressure so big bodies do not stall
  on a full RX ring (app-side flow control).
- [ ] [FEATURE][P2] Enable guest-to-guest loopback (`LWIP_NETIF_LOOPBACK` + net-stack loopback
  polling) so an in-guest server is reachable.
- [ ] [FEATURE][P2] Give `ata` real device DMA. There is no bus-master IDE (BMIDE/PRD)
  programming today, so every transfer is PIO regardless of the `dma_*`
  scaffolding. On QEMU's PIIX this means bus-master IDE; an AHCI controller
  (`ich9-ahci`) would be the better target and would also bring MSI, which
  legacy IDE cannot offer at all.
- [ ] [ENHANCEMENT][P2] Move the resident pci-bus request loop onto the coroutine/event-loop
  runtime. It blocks (never spins), which is sufficient while every request is
  answered from config space, but hot-plug will need it to originate requests
  while serving.
- [ ] [FEATURE][P2] PCI hot-plug: add a rescan opcode over `pci_scan_and_publish()` — small on
  its own, but knowing *when* to rescan needs an ACPI GPE/SCI path that does not
  exist yet. Depends on the coroutine-loop item above.
- [ ] [FEATURE][P2] Support multi-message plain MSI (cap `0x05`): needs a contiguous,
  naturally-aligned vector block from the kernel (an `msi_alloc_block`), so
  pci-bus currently reports MSI as exactly one vector
  (`src/services/pci_bus/pci_bus.c`, `msi_query`). Only the MSI-X path is
  exercised in-tree — no QEMU device in the default boot offers MSI without
  MSI-X.
- [ ] [ENHANCEMENT][P2] Steer MSI vectors at CPUs other than the BSP. Both `msi_x86_64.c`
  (`MSI_DEST_APIC_ID`) and `ioapic_program_rtes()` hardcode LAPIC 0; changing
  one without the other splits interrupt affinity across two models.
- [ ] [CLEANUP][P2] Move the kernel notify-type space (`IPC_IRQ_EVENT_TYPE` 0xFF00,
  `IPC_MSI_EVENT_TYPE` 0xFF01) into `abi/opcodes.yaml`. Both are currently
  hand-mirrored into each driver source instead of generated.
- [ ] [FEATURE][P2] Define the net owner-push wire protocol so TX/RX carry an explicit
  client `buffer_id`/grant instead of overloading `msg.arg0`/`arg1`
  (`src/drivers/net/virtio_net/virtio_net.c:479,718,752,775,900` `FIXME(owner-push)`).
- [ ] [FEATURE][P2] Add a multi-interface ifcfg selector so boot config can target non-default
  interfaces (`src/services/net_stack/net_stack.c:977` `FIXME(multinet-ifcfg)`).
- [ ] [ENHANCEMENT][P2] Evaluate a packet DMA fast path that removes the RX copy (only after the
  negative-path/restart/link-down test coverage lands).
- [ ] [ENHANCEMENT][P2] Minor: expand the net-stack lwIP diagnostic `vprintf`
  (`net_stack.c:316`) and source net-stack's clock directly from a native
  driver-api millisecond hook (`src/services/net_stack/port.c:34`).


- [ ] [ENHANCEMENT][P2] Raise `MEM_ALIGNMENT` to 8 in `lwipopts.h`. It is 4 on an
  LP64 x86_64 target against lwIP's guidance of 8 for 64-bit platforms; it
  works only because x86 tolerates misaligned access
  (`src/services/net_stack/lwipopts.h`).
- [ ] [CLEANUP][P3] Use `IP_IFADDR_RECORD_BYTES` in `ip`'s `cmd_show` instead of the
  hardcoded `24u` it repeats twice; a record-size change would otherwise desync
  silently (`src/utils/ip/ip.c`).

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
- [ ] [BUG][P2] Typed-ahead console input past about 256 bytes is lost. Lines
  typed in one write faster than the shell runs them stop arriving after
  roughly 250 bytes -- three 77-byte `echo` lines and part of a fourth -- and
  the rest never reaches the shell, on x86_64 (16550) and aarch64 (PL011)
  alike, so the limit is in the shared path (serial driver ring -> vt slot
  input -> cli), not a UART. Reproduce by sending twenty `echo burstNN <60 x>`
  lines in one QemuSession.send() and expecting every output line; it was a
  candidate regression test for the PL011 receive race and failed for this
  reason instead. Find which buffer drops instead of holding, and give it
  backpressure rather than a larger size.
- [ ] [BUG][P2] The CLI can lose the ability to resolve ANY command mid-session:
  after two successful `blkinfo` execs it answered `no such command found:
  blkinfo` to every later attempt, permanently and within 20 ms — too fast to be
  a timed-out FS request. Captured once under `wasm3_smp` in the filesystem
  battery (run 33324196644 job 99291355777, `test_virtio_blk`), green on the
  rerun of the same commit and on 8 local runs (1, 4 and 16 vCPU), so it is
  load-dependent, not deterministic.

  `cli_resolve_exec_path` fails only when every PATH candidate's `fopen` fails,
  and `open()` fails fast when `libc_fs_stage_path` cannot acquire a transfer
  buffer — so the suspect is a per-context transfer-buffer leak on the exec
  path, not the FS lookup itself. `g_pending_spawn_bid` is released when the
  PENDING_EXEC reply arrives (`cli.c`); an exec whose reply is dropped or
  mismatched leaks its buffer, and the CLI acquires one per exec. Confirm by
  counting a context's live buffers across execs before changing anything.

- [ ] [BUG][P2] `gfx-smoke` can page-fault the kernel inside WARP's linear-memory
  growth. Captured once locally on `warp_smp` (`run-qemu-test`, 4 vCPU) right
  after `[test] gfx smoke visible done`, green on 4 further runs of the same
  tree, so it is load-dependent rather than deterministic.

  The fault is a kernel `#PF` with `err=0` (a not-present read) at
  `cr2=0xffffffff84746000`, inside `memcpy` called from `warp_krealloc` —
  `ActiveMemoryManager::probe` → `ensureLinearSize` → `ensureCapacityForLinearSize`
  → `ExtendableMemory::extensionRequest` → `WasmModule::runtimeMemoryAllocFnc`.
  So the guest asked to grow its linear memory and the copy into the new
  allocation walked off the end of a mapping, which points at the reallocation
  itself rather than at anything gfx-specific; `gfx-smoke` is simply the guest
  that grows.

  Note this is the reserve-then-commit linmem path (`architecture/06`), which is
  supposed to make a grow non-relocating — a `krealloc` + `memcpy` in the growth
  path is itself worth explaining before diagnosing the fault. A second CPU was
  concurrently in `warp_sync_linmem_for_pid`, which is where to look first.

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

- [ ] [TEST][P2] The overlay-unmap fix (`de9bc5e71e`) has a GUARD, not a
  demonstration. `tests/test_gfx_surface_recycle.py` asserts the mechanism and
  the consequence on a graphical boot, but it passes against a tree with the fix
  reverted, so it has never been shown to fail.

  The precondition is why: only SLOT-BACKED linear memory is affected, and a
  block moves into a dedicated VA slot only on its first page-backed grow
  (`warp_linmem_move`, `src/kernel/warp/shim.cpp`). The reserve hint used to be
  one global that a concurrent spawn could overwrite, so slot-backing depended
  on startup order; it is per pid now, and a block that cannot move is refused
  rather than relocated, so slot-backing depends only on whether the app grows.

  A deterministic test needs an app whose linmem is FORCED onto a slot, then
  mapping and unmapping an overlay over it and mapping again. `surface_attach`'s
  remap stage is that shape already and passes either way, because that app is
  not slot-backed: make it grow its linear memory before the overlay
  (`examples/c/linmem_hold` shows the grow) and the case becomes a real
  regression test on any machine.

- [ ] [CLEANUP][P3] libui returns bare -1 for real failures, so an app can say a
  UI call failed and not why. 63 sites across 20 functions in
  `src/libui/include/wasmos/libui.h`; the TODO above `ui_send_gfx_raw` names them.

  `ui_send_gfx_raw`, `ui_send_gfx` and `ui_realloc_buffer` are already converted:
  a resize failure was reporting `unknown`, and a caller could not tell a full
  compositor queue from an exhausted buffer pool.

  The four `ui_find_*_at` helpers must KEEP returning -1 — there it means "no
  component at this point", a sentinel rather than an error, and packing it would
  turn an ordinary miss into a failure. Check each site for which kind it is
  before converting; the count is not the work.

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

- [ ] [BUG][P1] `WASMOS_IPC_HANGUP` reaches PRIVATE reply endpoints, where
  synchronous waits do not expect it. A hangup goes to every endpoint the dead
  process sent to, and a backend's replies go to fs-manager's
  `g_reply_endpoint`, so a filesystem backend that exits (an unmounted tmpfs)
  leaves a hangup there. Seen in CI run 40760260513 as `[ipc-discard]
  fs-manager/forward ... dropped type=0xff03`: `forward_request` survives it,
  but `fsmgr_pull_backend` takes the FIRST message on that endpoint and requires
  it to be `FSMGR_IPC_BACKEND_INFO_RESP`, so a stray hangup fails the pull and
  the backend is never registered. That is one more way for `/boot` to stay
  unmounted (the P0 below). Every service that waits on a private reply
  endpoint with `select_one` + a type check has the same exposure. The decision
  is a contract one, not a patch per site: either the kernel stops recording a
  contact for a REPLY (it would need to know a message's kind, which only
  `abi/opcodes.yaml` records), or every synchronous wait tolerates unsolicited
  messages, which `wasmos_sys_ipc_await_reply` already does and the raw
  `select_one` sites do not. fs-manager itself no longer has the exposure: it
  waits on no reply since `a9ae83565`, and its pending records match an answer
  by request id. The other raw `select_one` sites still do.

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

- [ ] [BUG][P3] A VT/CLI livelock (VT yield-spinning in `vt_ipc_reply_retry`)
  was seen in the same wasm3 sessions as the IPC-slot leak above. That leak
  does not explain it: only processes started after the slot table filled lost
  their receives, and VT starts at boot. Unattributed; re-check whether it
  recurs now that long sessions no longer exhaust the table.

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

- [ ] [REFACTOR][P2] Remove the PROCESS_MAX_COUNT ceiling without giving up slot
  stability. The count is a compile-time guess a boot has to fit under, and it has
  already cost one regression: at 48 the ring3 boot tree sat exactly on it, so
  adding one long-lived driver broke `run-qemu-ring3-test`. Raising it to 64 buys
  time, not a fix.

  An id-map is NOT the replacement. `g_processes[]` is not a fixed array for
  lookup speed -- it is fixed so that a POINTER into it stays valid:
  `process_find_by_pid` runs LOCK-FREE in the dispatch hot path, and
  `cpu_local()->current_process` caches a raw `process_t*` across operations. A
  container that rehashes or reallocates breaks exactly that, which is the hard
  half; the lookup is the easy half.

  The reach is also wider than the process table. Nine files size a PARALLEL
  slot-indexed table from the same macro -- `wasm3/link.c` (`g_wasm_last_slots`,
  `g_wasm_block_slots`, `g_wasm_fs_peer_slots`), `wasm3/shim.c`, `wasm_driver.c`,
  `warp/link.cpp` (`PROCESS_MAX_COUNT * 32` overlay slots), `syscall.c`,
  `native_driver.c` -- so swapping the process table alone fixes the wrong half
  and leaves every one of those still bounded.

  The shape that keeps the invariants is CHUNKED slabs, the pattern
  `fs_manager`'s client-state list already uses in this tree: a chunk is
  allocated once from `kmem_alloc` and never moves, so pointers stay valid and the
  lock-free reader survives, while the table grows on demand. The per-runtime
  parallel tables want folding into the process record (or into their own chunk
  list) in the same pass, which is what makes this a piece of work rather than a
  one-liner.

  Mitigated meanwhile: `process_find_slot` reports the table filling at 3/4
  occupancy and reports exhaustion, so the ceiling warns before it bites.

- [ ] [BUG][P3] A refused service-class claim gets NO REPLY, so the registering
  driver blocks in its bring-up call forever instead of learning it lost. The
  class registry refuses a second owner claiming a live `(class, instance)`
  (`service_class_registry_add`), and `pm_handle_register_desc` answers that — and
  every other failure on the path, including the capability check — by returning
  without sending a message (`src/kernel/process_manager_services.c`). A driver
  calls this synchronously during bring-up (`driver.call`, `wasmos_svc_register`)
  and has no timeout, so a duplicate instance is a hang rather than a diagnosable
  failure. Answer with `SVC_IPC_ERROR` carrying a packed `WASMOS_ERR_PROC_*`.

  Reachable today only by a genuine instance collision, which every shipped
  provider derives so as to avoid; it becomes reachable the moment two providers
  disagree about an identity.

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
- [ ] [CLEANUP][P2] Convert the boundary-crossing bare `-1`s left in the files the
  console-routing change touched: `src/kernel/native_driver.c` (the `nd_*` driver
  API returns, ~40 sites), `src/kernel/serial.c` (`serial_read_char` and the
  remote-read helpers), `src/services/vt/vt_main.c` (~27, mostly internal; check
  which reach an IPC reply), and `src/services/cli/cli.c` (~78, mostly internal
  helpers). Left out of that change because converting ~150 sites would have
  buried it; `nd_console_write` and `klog_register_ring` were converted.
- [ ] [CLEANUP][P3] Delete `console_ring_t` and the plumbing that fills it now that nothing
  drains it: the kernel producer (`src/kernel/serial.c` `serial_ring_write`,
  `serial_console_ring_id`, `serial_console_ring_ptr`), the native driver API's
  `console_ring_id` (an ABI version bump), and the type itself in
  `src/drivers/include/wasmos_driver_abi.h`. The klog ring replaced it.
- [ ] [ENHANCEMENT][P3] Rotate `/var/log/messages` instead of truncating it. The
  logger (`src/services/logger/logger.c`) truncates the file at 1 MiB because the
  async FS client has no rename; add `wasmos_sys_wasm_fs_rename_async` to libsys
  (and its Rust, Go and Zig coroutine wrappers) and move the file to
  `messages.1` at the cap.
- [ ] [FEATURE][P3] Keep the system log across reboots. `/var/log/messages` lives on
  the tmpfs root. A `log.file=` kernel option (or a sysinit setting) could point
  the logger at a disk filesystem (`/wfs`, `/user`).
- [ ] [ENHANCEMENT][P3] Move the console slot's shell out of `sysinit.rc` too, so the vt owns
  every shell. The vt already spawns one per slot on first use; the console
  slot's is still started by `sysinit.rc`, last, because the first prompt is what
  the test framework reads as "the system is up". Spawning it from the vt (which
  comes up early) put that prompt in the middle of boot and made tests drive a
  half-started system — a since-retired IPC lifecycle test failed that way. Needs the
  readiness contract to stop keying off the first prompt first.

Other graphics/VT/UI:

- [x] [BUG][P1] Reclaim old libui font buffers when text buffers grow, and the
  compositor's title-glyph buffers on growth. DONE with the transfer-buffer
  migration: `ui_font_ensure_buffer` and the compositor's `ensure_font_buffer`
  both release the previous buffer before publishing the new one, and the
  release cascade-revokes its borrow, so neither an id nor a grant is stranded.
- [ ] [ENHANCEMENT][P2] Make `libui`, font-service, and compositor allocation/index arithmetic
  overflow-safe: validate dimensions before multiplication, compute buffer
  indexes in `usize`, and cap growth before capacity doubling.
- [x] [FEATURE][P2] Add an explicit mode-set / update-framebuffer-info path for runtime
  mode changes. Done: after its adapter accepts a mode the framebuffer driver
  reports it through the native API's `framebuffer_set_geometry`
  (`framebuffer_set_geometry`, `src/kernel/framebuffer.c`; only the registered
  framebuffer driver may), so the compositor, which remaps from the kernel's
  framebuffer info, follows the change (`tests/test_ramfb_mode.py`).
- [ ] [ENHANCEMENT][P2] Make VT cell/reply/replay writes robust under framebuffer backpressure;
  they are best-effort today and drop on persistent queue-full
  (`src/services/vt/vt_main.c:244,287,892`).
- [ ] [BUG][P1] Reproduce and fix the deferred rapid-TTY-switch prompt
  duplication/misalignment (`src/services/vt/vt_main.c:1755`); keep deferred
  until a stable repro exists.
- [ ] [FEATURE][P2] Add a real WASM link step to the AssemblyScript `libui` build (currently a
  stub — `src/libui/assemblyscript/libui.ts:133`).
- [ ] [ENHANCEMENT][P2] Add script-engine diagnostics for unclosed `if` blocks (the EOF
  `total_depth > 0` warn path is a no-op) and preserve the documented `script`
  vs `source` environment-scope semantics.
- [ ] [FEATURE][P2] Expand VT behavior only from an explicit compatibility need: richer ANSI,
  UTF-8, scrollback, or input APIs should each include focused behavioral tests.


- [ ] [BUG][P1] Type-check `ui_component_set_text`. It casts `component_data` to
  `ui_text_data_t*` with no check, so setting text on a LIST_VIEW, TREE_VIEW,
  SCROLL_VIEW or MENU_BAR reinterprets that component's data
  (`src/libui/include/wasmos/libui.h:676` `FIXME`).
- [ ] [BUG][P1] Destroy an open popup's compositor window at teardown.
  `ui_menu_item_destroy_data` releases only its own surface, leaking the
  compositor window (`src/libui/include/wasmos/libui_menu_item.h` `FIXME`).
- [ ] [BUG][P3] Add the '9' glyph to `drawDigit3x5`; the table holds 0-8 and the guard
  rejects 9 (`src/libui/assemblyscript/libui.ts`).
- [ ] [CLEANUP][P3] Remove the no-op self-assignment `d->list.capacity = d->list.capacity`
  (`src/libui/include/wasmos/libui_dropdown.h:69` `FIXME`).
- [x] [BUG][P1] Flush after the tetris back-buffer blit under wasm3, or gate the
  app on WARP. MOOT. Tetris presents into a transfer buffer it owns, and
  `xfer_buffer_map` places that buffer's own frames in linear memory on BOTH
  runtimes (`tests/test_xfer_map_alias.py`), so the blit reaches the compositor
  with no write-back call on either. The runtime-specific hazard was the shmem
  overlay's, and it went with it.


- [ ] [BUG][P1] Apply the scroll offset when hit-testing scroll-view children.
  `ui_layout_scroll_view` assigns child bounds without it and
  `ui_render_component_clip` subtracts `offset_y` only at paint time, while
  `ui_find_clickable_at`/`ui_find_component_at` test the raw `bounds` -- so a
  click inside a scrolled container does not match what is on screen
  (`src/libui/include/wasmos/libui.h`,
  `src/libui/include/wasmos/libui_scroll_view.h`).
- [ ] [BUG][P1] Type-check `ui_component_text_len`, which has the same missing check
  as `ui_component_set_text` and reinterprets LIST_VIEW/TREE_VIEW/SCROLL_VIEW/
  MENU_BAR data as `ui_text_data_t` (`src/libui/include/wasmos/libui.h`).
- [ ] [BUG][P1] Make "no selection" representable. `ui_component_alloc` and
  `ui_component_collection_clear` set `selected = -1`, but the list, tree and
  dropdown layout passes clamp it to 0 for a non-empty collection, so the state
  cannot survive a layout (`src/libui/include/wasmos/libui.h`).
- [ ] [BUG][P1] Reopen a menu popup when its entries change without changing the
  child count: `ui_menu_item_sync_popup` compares only the height, so replacing
  entries leaves a stale popup (`src/libui/include/wasmos/libui_menu_item.h`).
- [ ] [ENHANCEMENT][P2] Split `ui_component_list_append`'s return: it yields a row
  index for LIST_VIEW/TREE_VIEW/DROPDOWN but a component id for MENU_ITEM, two
  incompatible non-negative domains a caller cannot tell apart
  (`src/libui/include/wasmos/libui.h`).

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
- [ ] [BUG][P2] Doom's F2 (save), F3 (load) and F4 (volume) never arrive: on vt-0
  the vt takes F2..F4 as slot-switch hotkeys before forwarding
  (`vt_handle_key_notify`), so a gfx app cannot bind them. The menu reaches the
  same functions.
- [ ] [ENHANCEMENT][P3] Doom does not survive a compositor restart: it follows the
  "gfx" name only until the first bind (`examples/c/doom/doom_wasmos.c`,
  `on_gfx_bound`), so a restarted compositor leaves it presenting to a dead
  endpoint. Re-create the window and re-attach the surface on a new bind.
- [x] [BUG][P1] Quitting Doom trapped before anything was saved. `D_DoomMain`
  registers `I_AtExit((atexit_func_t) G_CheckDemoStatus, true)`
  (`libs/doomgeneric/doomgeneric/d_main.c`), a `boolean (void)` called through a
  `void (*)(void)`; wasm's `call_indirect` checks the signature, so `I_Quit`
  trapped. Fixed in the port: it links with `-Wl,--wrap=I_AtExit` and registers
  a correctly typed adapter instead, and sets `show_endoom = 0` (the ENDOOM exit
  function ends in `exit(0)` before the window teardown). `tests/test_doom.py`
  `test_d` quits twice. Regression: 2026-12-03-doom-quit-trap.
- [ ] [ENHANCEMENT][P3] Doom's engine settings (volume, screen size, gamma,
  messages) never persist: doomgeneric compiles `LoadDefaultCollection` and
  `SaveDefaultCollection` out without `ORIGCODE`. Turning `ORIGCODE` on for
  `m_config.c` alone would also move the savegame directory
  (`M_GetSaveGameDir`). The port keeps its own settings (fullscreen) in
  `/games/doom/.wasmos.cfg`; a port-side load/save over the engine's
  `default_t` tables needs an accessor the subtree does not export.
- [ ] [ENHANCEMENT][P3] Doom's fullscreen window sits below the menu bar, which
  is TOPMOST in the system z-band and covers the top of the frame. Making Doom
  TOPMOST would only tie with the bar and would cover its popups. A compositor
  fullscreen state (above the shell, hiding the bar while focused) is the fix.
- [ ] [ENHANCEMENT][P3] Leaving Doom's fullscreen centres the window instead of
  restoring where it was: the gfx protocol has no request that reports a
  window's position (`GFX_IPC_LIST_WINDOWS` answers id and owner only), so the
  port cannot remember it. A window-geometry query, or the compositor's own
  maximize/restore exposed as a request, would let it.
- [ ] [TEST][P2] Run `tests/test_doom.py` under wasm3. The engine's render loop
  makes no host call for whole frames, and a wasm3 guest is not preempted
  between host calls, so on a single-CPU wasm3 tree Doom can hold its CPU for a
  frame at a time. Only the aarch64 WARP SMP tree has run it.
- [ ] [TEST][P2] Check the other languages' allocators against a non-contiguous
  `memory.grow`. Since a WARP overlay window is committed above the module's
  formal size, the next `memory.grow` returns pages above the window, not where
  the allocator's last pages ended. libc's `malloc` handles it
  (2026-11-30-heap-grows-through-overlay); the Rust, Zig, TinyGo and
  AssemblyScript allocators have not been checked.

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
- [ ] [FEATURE][P2] End only the process behind an uncorrected SError taken
  from EL0 on aarch64, instead of panicking (`aarch64_exception` TODO,
  `src/kernel/arch/aarch64/cpu_aarch64.c`) -- for example an asynchronous
  external abort on a device or DMA window the process was granted. The error
  is asynchronous, so the process current when it is taken need not be the one
  that caused it; attributing it needs error synchronization at exception entry
  (IESB, or an ESB in the vectors) or the address in the RAS error record.
  QEMU `virt` raises no RAS SErrors, so the path is reachable only on hardware.
- [ ] [FEATURE][P3] virtio-tablet (absolute pointer): `virtio_input` refuses a
  device with only absolute axes, because `MOUSE_IPC_MOVE_NOTIFY` carries
  relative 8-bit deltas only. A tablet needs an absolute pointer event.
- [ ] [BUG][P3] Input drivers drop a notify that a full subscriber queue
  refuses (`virtio_input_events.c` `vin_notify_all`, and the PS/2 `keyboard` and
  `mouse` drivers alike): a lost key or button release leaves the client seeing
  it held. Needs a bounded per-subscriber backlog retried from the loop, in
  order; dropping must then be an explicit overflow, not a silent loss.
- [ ] [TEST][P3] `tests/test_virtio_input.py` checks the keyboard end to end
  but not mouse motion: QMP relative motion injected into a `-nographic`
  session never reached the virtio mouse locally (verified interactively on a
  display instead).
- [ ] [TEST][P3] CI builds only the default clock (PL031); `WASMOS_RTC_EFI` is
  verified locally (`run-qemu-test`, boot-and-init). A battery cannot be scoped
  to one configuration, so covering it means a second aarch64 config in
  `tests/batteries.json` or a dedicated job.
- [ ] [FEATURE][P3] The firmware clock reports the firmware's wall time
  unconverted: a firmware configured with a time zone yields local time
  (`TODO(efi-rtc-timezone)`, `src/kernel/efi_rtc.c`). edk2 on QEMU virt leaves
  the zone unspecified, so the time is the PL031's UTC.
- [x] [FEATURE][P2] Runtime mode setting through virtio-gpu. An FBTEXT server
  with a presenter but no adapter backend offers the listed modes and asks the
  presenter (`DISPLAY_IPC_SET_MODE_REQ`, descriptor in its own buffer),
  answering SET_RESOLUTION once the presenter has; `virtio_gpu` swaps scanout 0
  onto a resource at the new geometry over the same pages. The loader reserves
  the blit-only scanout for the largest listed mode. `test_virtio_gpu`
  (`VirtioGpuModeTest`) covers modes below and above the boot mode on both
  machines; `test_vt_mode_regrid` runs on aarch64's virtio GPU.
- [ ] [FEATURE][P2] virtio-gpu 3D (VIRGL / venus contexts): the `display`
  service grows into the GPU service the compositor submits command streams to
  -- the seam for forwarding the compositor's draw lists (see the compositor
  entry above).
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
- [ ] [FEATURE][P2] PCI INTx routing on aarch64 from the host bridge's ACPI
  `_PRT` instead of QEMU `virt`'s fixed swizzle (`pci_cfg_aarch64.c` TODO). The
  `_PRT` is AML in the DSDT, so this needs an AML interpreter in the kernel or
  acpi-bus.
- [ ] [ENHANCEMENT][P3] Map aarch64 platform devices above the direct map's
  device GiB (`KERNEL_DIRECT_MAP_DEVICE_BYTES`): a GIC there is refused at boot,
  and an ITS or a console UART there is left unused (`gic_aarch64.c`,
  `its_aarch64.c`, `platform_aarch64.c` TODOs). QEMU `virt` places all of them
  in the first GiB.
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
- [ ] [FEATURE][P3] The same on a GIC with two security states, where Group 0
  is the secure world's and the stop is still an ordinary SGI
  (`smp_aarch64.c` TODO): a GICv3 pseudo-NMI (priority masking through
  `ICC_PMR_EL1`) would reach it.
- [x] [ENHANCEMENT][P2] Per-root ASIDs, so a root switch keeps the other roots'
  TLB entries. DONE: 8-bit ASIDs carried in the root value (TTBR0 format),
  every TTBR0 leaf non-global, ASID reuse after a full invalidation, a shared
  overflow ASID flushed on switch-in (`debug.asid_test=1`,
  `tests/test_tlb_shootdown.py`).
- [ ] [ENHANCEMENT][P3] aarch64 kernel exception frames: an EL1 frame's `sp`
  is recorded but not restored, so an interrupted kernel context cannot be
  resumed on another stack, and there is no separate exception stack, so a
  kernel stack overflow faults onto the overflowed stack (`vectors.S` TODO).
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
- [ ] [TEST][P3] A withdrawal by `trust remove-key` / `trust disallow` is
  checked inside the guest only (`tests/test_trust.py`): QEMU's `fat:rw:` ESP
  writes created and appended files back to the host directory, but not a
  deleted file or a truncation, so a restart test over that directory sees the
  withdrawn key again. Needs an ESP on a disk image the guest writes directly.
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
- [ ] [FEATURE][P3] Cache maintenance for DMA on non-coherent aarch64 platforms.
  `xfer_buffer_dma_sync` validates the mapping and range and does nothing else
  (`src/kernel/xfer_buffer/xfer_buffer.c`); that is correct on QEMU `virt`, whose
  DMA is cache-coherent, but a platform without coherent DMA needs clean
  (`DC CVAC`) for to-device and invalidate (`DC IVAC`) for from-device, honouring
  the sync direction the host call already carries. Found by the weak-memory
  audit.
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
- [ ] [CLEANUP][P2] Reconcile the diverged duplicate headers
  `src/libc/include/wasmos/{mutex,rtc_ipc}.h` and
  `src/libsys/wasm/include/wasmos/{mutex,rtc_ipc}.h`. The SDK sysroot ships
  libc's copy (include-search order; `scripts/sdk_stage.py` TODO), so a libsys
  object and an SDK app can see different declarations under one name.
- [ ] [BUG][P2] Host unit tests do not rebuild when a header they reach only
  through `-iquote` or a relative `#include "../.."` changes:
  `tests/unit/BUILD.py` `_inputs` tracks the listed sources and the headers
  under `-I<dir>` arguments only (multi-source commands get no depfile). A
  changed `wasmos_driver_abi.h` left `test_supervisor_unit` running its old
  binary and reporting ok while its source no longer compiled. Track
  `-iquote`/`-include` arguments and the quoted includes of every listed
  source (or give each suite a depfile), with a regression test that a header
  edit rebuilds the suite.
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
- [ ] [FEATURE][P2] Finish the toolchain SDK's remaining Stage 1 milestones
  (`docs/toolchain.md`): build `compiler-rt` builtins for wasm32 if a guest ever
  needs `__int128` — measured to be the ONLY shape that needs them, reaching eight
  symbols (`__multi3`, `__udivti3`, `__divti3`, `__umodti3`, `__modti3`,
  `__fixdfti`, `__fixunsdfti`, `__floatuntidf`); 64-bit arithmetic and float
  conversions are native wasm instructions and need nothing, nothing in tree uses
  `__int128`, and `tests/test_sdk_arithmetic.py` pins that boundary, so this is a
  gap to close on demand rather than a missing piece; and ship a standalone SDK
  build that does not borrow the host LLVM. Stage 2 (a native
  `wasm32-unknown-wasmos` LLVM triple) follows those.
- [ ] [ENHANCEMENT][P3] Guest builds are not reproducible across hosts: clang's
  wasm driver runs Binaryen `wasm-opt` after every link at `-O*` if one is on
  `PATH` (for example `node_modules/.bin`), and skips it otherwise, so the same
  tree produces different guest `.wasm` depending on the shell. Binaryen also
  deletes `atomic.fence` (fences order only atomics in the wasm memory model),
  which is why guest ordering uses atomic index accesses, never fences.
  `--no-wasm-opt` everywhere was measured at ~30% larger guests (1.81 -> 2.35 MB);
  the fix is to resolve one pinned `wasm-opt` in `./configure` and pass it
  explicitly, or to fail when none is found.
- [ ] [ENHANCEMENT][P3] Decide whether the 32 KiB layout budget
  (`WASMOS_ZIG_USER_VA_LIMIT`, enforced by `scripts/wasm_stack_check.py`) should be
  relaxed or dropped. The reason it existed is gone: it was documented as a
  pointer-validity rule — a fixed 16-page `MEM_REGION_WASM_LINEAR` mirror bounding
  every host-call pointer, so globals above it fail silently — and reserved-VA
  linmem made that false, because `mm_context_rebind_wasm_linear` and
  `mm_context_bind_wasm_linear_scattered` resize that region to the guest's real
  linear memory. Measured 2026-08-21: a Zig module built `--stack 1048576` (data at
  `0x100000`, failing the check) ran `console_write` and `xfer_buffer_read` with
  pointers above 1 MB under **both** WARP and wasm3. The check is kept as a *size*
  guard — it catches a module that reverted to its toolchain's 1 MB default and so
  needs 2 MiB of declared memory instead of one page — and the comments now say so.
  What is left is a judgement call: keep it as a size guard, raise the number, or
  drop it and let each app declare the memory it wants. (The divergence that
  prompted this is gone: `examples/rust/hello` builds through `wasmos-rustc` now, so
  it takes the same small-stack layout as an SDK-built module and passes the check
  where it used to fail it.)
- [ ] [BUG][P2] `wasmos-rustc`, `wasmos-zig` and `wasmos-tinygo` drop every argument
  that is not a source file of their language or a `.c` file, without a diagnostic,
  so `-lmonocypher` (or any `-l`/`-L`/`.a`) never reaches the link and the app fails
  later with undefined symbols. The SDK's `libmonocypher.a` is therefore usable from
  C and C++ only. Pass library arguments through (`-C link-arg=` for Rust, the
  `zig build-exe` command line for Zig, the generated target file's `ldflags` for
  TinyGo), reject anything else by name, and ship a Rust `extern "C"` module for
  Monocypher. AssemblyScript has no link step and is out of reach of a static
  library.
- [ ] [TEST][P3] Run the SDK's *compilers* on Linux. The wrappers themselves are
  covered: all eight parse and run their argument handling, manifest reading and
  path resolution under busybox `ash`/`awk` on Linux (harsher than CI's `dash`),
  relocation and symlinked invocation included. What has only ever run on macOS is
  the compilation itself. CI's `defconfig` job installs every language toolchain and
  builds `run-qemu-test`, and each SDK smoke app is a dependency of the kernel
  target, so the first CI run of this branch is that check — it just has not run
  yet.
- [ ] [TEST][P2] Give the host suite a way to test wasm32-only libc behaviour.
  Some defects are invisible on the host by construction: `%lld`/`%llx` truncated
  to 32 bits because `vsnprintf` cast `long long` through `long`, which is 64-bit
  on the host and 32-bit on wasm32, so `test_libc_stdio.c`'s existing `%lld`
  cases passed throughout and the fix is verified by inspection alone. The only
  wasm32 coverage today is `test_go_abi_sizes.c`, which is `-fsyntax-only` and
  therefore limited to `_Static_assert`. A runtime harness would need a C module
  compiled `--target=wasm32` and executed — node with a stub import table, as
  `tests/unit/{as,go}/run_*_test.mjs` already do for those languages, is the
  cheapest route and would serve every future bug of this class.
- [ ] [TEST][P2] Cover `fread`/`fwrite`. Both were fixed (short reads no longer
  report EOF, short writes now raise the error flag) with no test, because a
  `FILE` here is backed by an fd whose `read`/`write` go through FS IPC, and the
  host suite has no stub for that layer. A fake backend would also make the
  console-vs-file split testable, which is where the remaining `read`/`write`
  ABI-limit item lives (`src/libc/src/unistd.c`).
- [ ] [TEST][P2] Add focused stress/negative tests for TLB shootdown, service restart,
  futures cancellation, virtio-serial transport, networking link-down/restart,
  and new DMA paths.
- [ ] [TEST][P2] Add graphical input-injection tests only after virtio-serial transport is
  usable; use distinct sockets and never run QEMU sessions in parallel.
- [ ] [ENHANCEMENT][P2] Make `scripts/quality.sh:235` clang-tidy lint C++ sources
  (missing `--extra-arg` flags).
- [ ] [DOCS][P2] Keep architecture documents authoritative for design, `STATUS.md` concise
  for current behavior, and this file limited to unfinished work.


- [ ] [TEST][P2] Restore coverage for the cases whose assertions no longer reach the
  documented scenario: the `sched_timeout_arm` 0-to-1 coercion is unreachable
  through `sched_event_wait` (`tests/unit/test_sched_event.c:312` `FIXME`);
  `test_malloc_overflow` cannot distinguish overflow handling from a heap the
  harness stubs dead (`tests/unit/test_libc_stdlib.c:89` `FIXME`); the P5
  work-steal case is pinned against the opposite field from the one the
  scheduler reads (`tests/unit/test_sched_runqueue.c:1450` `FIXME`); the libui
  key-decode clamp case reaches only the lower bound; `test_ipc.c` S4 duplicates
  Q10 rather than exhausting the select table.
- [ ] [TEST][P2] Align `stubs_native_libsys.c`'s `str_copy_bytes` with the real one. The
  stub accepts `src_len == 0` where `src/libc/src/string.c` refuses it, and
  `libsys_native.c` branches on that return, so host and target disagree
  (`tests/unit/stubs_native_libsys.c:7` `FIXME`).
- [ ] [TEST][P2] Correct the `user_mutex_user_try_lock`/`_unlock` stub arity. The stubs take
  2 parameters; `user_mutex.h` declares 4 and `syscall.c` calls with 4. It
  compiles only because the test never includes the header
  (`tests/unit/test_syscall_ipc.c`).
- [ ] [TEST][P2] Wire up or delete `tests/unit/include/spinlock.h`. Nothing includes it, so
  `-DWASMOS_TEST_USE_REAL_SPINLOCK_DECLS` has no effect
  (`tests/unit/include/spinlock.h:11` `TODO`).
- [ ] [TEST][P2] Make the threading selftest's join markers reflect what they name. Three
  markers are emitted from the wait/kill result, so a broken join-after-kill
  still prints "ok" (`src/kernel/kernel_threading_selftest_runtime.c:320`
  `FIXME`).


- [ ] [TEST][P2] Make `stubs_xfer_buffer_platform.c`'s `pfa_free_pages` model the
  real allocator. It is a total no-op, so both leaks and double-frees are
  invisible to every test built on it.
- [ ] [TEST][P2] Distinguish the `_noirq` spinlock forms in `stubs_spinlock.c`. On
  the host lock/unlock and their `_noirq` variants are interchangeable, so a
  mispaired acquire/release passes in tests and corrupts the preempt depth on
  target.
- [ ] [TEST][P2] Close the gaps in `tests/unit/include/sched_event.h`: it is
  layout-incompatible with the kernel struct (`wait_list` replaced by a pthread
  mutex/condvar), ignores `timeout_ms` so no timed-wait path is covered, and
  loses a wake raised before a waiter parks -- something the kernel's
  under-lock enqueue cannot do.
- [ ] [TEST][P2] Make `test_hostcall_ipc.cpp`'s timed-select rows actually reach a
  deadline. `timer_ticks()` is frozen and nothing calls `sched_timeout_check`,
  so `WASMOS_TIMEOUT` arrives via the spurious-wake path instead.

- [ ] [TEST][P2] Make `run-qemu-sched-stress-test` actually spread across CPUs, or
  stop claiming it does. Its pass condition is only "every worker finished with
  no orphans"; the summary line reports `cpus=`/`mask=` and nothing checks them.
  Observed over three runs with `online=4` every time: `cpus=3`, then `cpus=2
  mask=0x9` (CPUs 0 and 3) under `warp_smp`, and `cpus=1` under `wasm3_smp` --
  that last run forwarded all 2048 tokens on a single CPU and exercised no
  cross-CPU path at all.

  The cause is structural, not luck. The ring is a strict hand-off: each
  `ipc_send_from` wakes the next worker, and `sched_wake_thread` enqueues a woken
  thread on the **waking** CPU's queue (`src/kernel/sched_thread.c:634`), with
  `WASMOS_SCHED_CALLER_CPU_BIAS` (Kconfig, `default y`, `Kconfig:73`) also
  rewriting `last_cpu` to the waker's CPU. A token therefore follows whichever
  CPU currently holds it, and only work stealing moves it. With
  `SMP_STRESS_TOKENS` (4) at most equal to the core count, the ring can sit
  entirely on one CPU while satisfying every assertion.

  So the fix is not just asserting `cpus > 1` -- that would make a green gate red
  without making it test more. Raising the token count above the core count, or
  giving workers disjoint affinity, is what would force the migration path;
  measure across configs and repeated boots first
  (`src/kernel/kernel_sched_smp_stress_runtime.c:140`).

- [ ] [BUG][P1] Confirm the SMP scheduler stress panic stays fixed. One cause is
  found and fixed: dispatch took no exclusive claim on the thread it was about
  to run, so two CPUs could resume one `process_context_t` on one kernel stack
  and the thread resumed a torn rip (`cpu_sched_claim_for_dispatch`, pinned by
  `X7 one dispatch per thread` in `tests/unit/test_sched_concurrency.c`).

  Reopen — do not re-diagnose from scratch — if `FAIL: SMP scheduler stress test
  did not pass (stalled ring)` recurs with a `reason : cpu_exception` panic. The
  two original captures, both on the SMP defconfig jobs (the only ones that run
  `run-qemu-sched-stress-test`), were run 31949875433 (`wasm3_smp`, `a=0x0e`) and
  run 31970194315 (`warp_smp`, `a=0x06` at `rip=ffffffff803a2860`). Both resumed
  a rip inside `g_cpus`; `cpu_local_t.self` is its own address, which is why the
  bytes at that rip read as a pointer to themselves.

  What the fix is NOT verified against: whether it was the only cause. The
  panic's natural rate is roughly 1 boot in 40, so the 85 clean stress boots it
  has since survived (40 `warp_smp`, 25 instrumented `warp_smp`, 20 `wasm3_smp`,
  all Linux/MTTCG) do not resolve a second mechanism if one exists. The unit
  test is what pins this one.

  REOPENED. Third capture, run 33324196644 job 99291341629 (`warp_smp`,
  `a=0x0e`), and again on the rerun of the same commit, against a tree whose
  only delta from a green `warp_smp` job on main is documentation. Unlike the
  two earlier captures the panicking CPU resumed `rip=0`, not an address inside
  `g_cpus`: CPU 0 `pid=0 tid=0 rip=0000000000000000`, CPU 1 inside the WARP JIT
  (`vb::Frontend::startCompilation` under `wasm_driver_start` <- `pm_app_entry`),
  CPU 2 in `process_trampoline`, CPU 3 spinning in `spinlock_lock`. A null rip
  is a dispatch that resumed a context whose saved rip was never written, which
  the claim fix does not cover. Not reproducible on a fast 8-core host: 3/3
  clean stress boots there, so a slower 4-vCPU runner is part of the trigger.

  Reproducing needs a Linux x86 runner; MTTCG on Apple Silicon masks it. Force
  TCG (`WASMOS_QEMU_ACCEL=tcg`) and reset the OVMF vars file between boots:

      ./configure out/warp_smp configs/warp_smp_defconfig \
            --set WASMOS_SCHED_SMP_STRESS=y
      ninja -C out/warp_smp run-qemu-sched-stress-test

  A `[sched] claim lost` line means the race fired and the claim resolved it.

  FOURTH capture, run 39048670258 job 117442481201 (`wasm3_smp`, `a=0x0e`,
  cr2=`ffffffffffffffff`), on a branch whose delta from the green runs around it
  is filesystem tooling and a kernel allocator fix -- neither on a scheduler
  path. CPU 0 `pid=13 tid=23 rip=ffffffff80000512` under `process_schedule_once`,
  which is the P3 entry's shape exactly: KERNEL_HIGHER_HALF_BASE plus a tiny
  offset (0x512 against its recorded 0x507), same pid.

  Worth noting across captures: the SIBLING CPU is inside the runtime's compiler
  every time -- here CPU 1 in wasm3's `ReleaseCompilationCodePage` <-
  `CompileFunction` <- `m3_FindFunction` <- `wasm_driver_call_unlocked`, and in
  the third capture CPU 1 in `vb::Frontend::startCompilation`. Two different
  runtimes, the same position. Compilation is the longest uninterrupted stretch a
  guest thread spends in the kernel, so it may only be the widest window rather
  than a participant, but it has now held in three of four captures and is the
  one correlation the claim fix does not explain.

  FIFTH capture, run 39117014089 job 117644749852 (`wasm3_smp`), on a branch
  whose delta is a partition-manager rescan and a volume-claim fix -- again
  nothing on a scheduler path. CPU 0 `rip=ffffffff80000512`, the SAME offset as
  the fourth capture and the same shape as the first two. The other three CPUs
  were at `ffffffff80266420`, `ffffffff8022765f` and `ffffffff80200229`; the log
  expired before they could be resolved to symbols, because re-running the job
  discards the failed run's log. Capture the panic block BEFORE requesting a
  rerun -- `gh run view --job <id> --log-failed > file` while it is still red.

  SIXTH, SEVENTH and EIGHTH captures, all on PR #40 and all `rip=ffffffff80000512`:
  run 39121505505 jobs 117657876134 (`warp_smp`, `a=0x06`, `b=` the rip itself)
  and 117657876213 (`wasm3_smp`, `a=0x0e`, `cr2=ffffffffffffffff`) -- the SAME
  run, both runtimes, the same address -- and run 39124795842 job 117667540301
  (`wasm3_smp`, `a=0x0e`).

  **The resumed address is a SMALL INTEGER, and that is established.** Across
  the captures it has been `0x50` raw, and `0x507`/`0x512` with the higher-half
  base applied. `.text` begins at `0xffffffff80200000`, so `0xffffffff80000512`
  is 2 MiB BELOW `__kernel_start` -- no section, no symbol -- inside the
  higher-half window that maps physical 0..512 MiB. It is the alias of PHYSICAL
  `0x512`, which is why one capture took #UD (bytes present, not an
  instruction) and another #PF at the same address on a different runtime.

  **Which TRANSFER carries it is NOT established.** An earlier revision of this
  entry claimed the backtrace proved an indirect call through
  `process_t.entry`. It does not. `panic_backtrace` walks the RBP frame chain
  (`kpanic.c:73`), and a ring-0 context restore returns with `ret`
  (`arch/x86_64/context_switch.S:151`) without touching RBP -- so a backtrace
  naming `process_schedule_once` is equally consistent with a call made there
  and with a context resumed into a bad rip while RBP still held the
  scheduler's frame. The capture that followed that claim supports the restore
  reading rather than the call one: `rip=0x50` RAW, where both entry call sites
  apply `process_kernel_alias_addr` and would have produced `0xffffffff80000050`.

  Entry-field corruption is therefore a HYPOTHESIS, not a finding. So is
  context corruption. What is certain is that some pointer or saved rip becomes
  a small integer.

  Guards are in place at every transfer that can reach one
  (`process_validate_transfer_target`), each naming what it was transferring to:

  - the process entry call (`process.c`, the ring-0 trampoline),
  - the WORKER entry call (`process_run_worker_on_stack`) -- the SMP stress
    participants are kernel workers, so without this the one test that panics
    could not produce a diagnostic at all,
  - every ring-0 context restore (`context_switch_high`), which is the funnel
    the dispatch validator does not cover: `process_yield`'s return to the
    scheduler and the exit path both bypass `process_validate_thread_context`.

  A user context is skipped at the restore, as the dispatch validator skips
  one. That leaves a hole worth naming: a context whose `cs` is corrupted to
  ring 3 passes both unchecked.

  The next occurrence panics `invalid_transfer_target` naming WHICH transfer
  and whose pointer it was, instead of `cpu_exception` at an unmapped address.
  **What writes the small integer is still unknown** -- that is the remaining
  work, and these guards are what will narrow it.

  **ROOT CAUSE FOUND AND FIXED (2026-10-18). `cpu_local()->sched_ctx.rip` was
  never written on a CPU whose FIRST dispatch was a kernel worker.**

  The chain, all of it checkable by reading:

  - `context_switch` writes `out->rip` on the SAVE side only, as
    `leaq 1f(%rip), %rax; movq %rax, 128(%rdi)`
    (`arch/x86_64/context_switch.S`).
  - The scheduler context is saved that way only by the NON-worker dispatch,
    `context_switch_high(&cpu_local()->sched_ctx, run_ctx)`.
  - A kernel worker is dispatched through `process_run_worker_on_stack`
    instead, and the block above it snapshots `sched_ctx` BY HAND -- callee-
    saved registers, rsp, rflags, rax -- deliberately not rip, on the stated
    assumption that "RIP is always label-1, set by the last
    `context_switch_high(&sched_ctx, ...)` call".
  - That assumption fails on a CPU that has not yet taken a non-worker
    dispatch. `sched_ctx.rip` is then still 0 from initialisation.
  - The worker's first `process_yield` restores that context, and the restore
    PUSHES `ctx->rip` and `ret`s to it -- so the CPU returns to 0.

  Which is every property the entry has recorded: SMP only, because one CPU
  dispatches something else first; worst under the stress test, which spawns
  eight workers at once; intermittent, because it depends on which CPU happens
  to take a worker as its first dispatch; and `rip=0` exactly, in the capture
  where nothing had partially written the field.

  Fixed by exporting the resume label as `context_switch_resume` and having the
  worker snapshot write it, so the hand-made context says what a saved one
  would.

  NOT verifiable here: the bug needs a Linux x86 TCG runner, and MTTCG on Apple
  Silicon masks it. What was verified instead: the mechanism by reading the
  save, dispatch and restore paths; `run-qemu-test` clean; and the SMP
  scheduler stress gate green three times with zero guard hits.

  FIRST EVIDENCE FROM CI that it holds: commit e2ab1885, the first carrying this
  fix, passed its full matrix TWICE with zero failed jobs -- the first fully
  green commit on the branch, against roughly one red run in two before it. Two
  runs is not proof at this bug's rate, but it is the right direction and it is
  the only arm where both SMP stress jobs passed together. The guard is
  the standing detector -- if this recurs it panics `invalid_transfer_target`
  naming the thread, rather than jumping to zero.

  **THE GUARD CAUGHT IT (run 39144660427 job 117725943763, `wasm3_smp`), and
  what it caught is a ZEROED context, not a torn one:**

      [sched] invalid context restore target id=0000000000000000 name=(context)
      [sched] target=0000000000000000 (raw 0000000000000000)
      [sched] image=ffffffff80200000..ffffffff80409ae0
      reason : invalid_transfer_target

  `rip` is 0 and so is `cs` -- the whole `process_context_t` reads as never
  written, which `thread.c:33` leaves it as. So the mechanism is **a thread
  being dispatched whose context was never initialised**, matching the third
  capture's `rip=0` and NOT the "torn rip" the claim fix addressed. The small
  non-zero values (0x50, 0x507, 0x512) are presumably the same context caught
  with one field partially written; that is a hypothesis, not established.

  This is now a deterministic catch at the moment of the bad restore rather
  than a #UD or #PF wherever the CPU landed, so the next capture is evidence
  about the context instead of about the wreckage.

  Next question, and the one the capture could not answer: WHOSE context. The
  panic reported `id=0` because it identified the context by its own `cs`,
  which is zero like everything else in it. It now reports the CPU's current
  tid and process name instead, so the next occurrence names the thread.

  **The offset is not random, and that is the lead this entry has been missing.**
  Across eight captures it has been one of exactly TWO values: 0x507 twice and
  0x512 six times, with 0x512 in all of the last six. Two different runtimes
  produce it, and the FAULT VECTOR differs between them (#UD on warp, #PF on
  wasm3) while the address does not -- which is what you would see if the rip is
  a fixed bogus value and the vector depends only on what happens to be mapped
  there. A dispatch resuming a torn context would land on whatever bytes the
  tear left; landing on the same small integer six times running means something
  deterministic WRITES it. Worth chasing as "what assigns 0x512?" before chasing
  the scheduler again: 0x512 = 1298 and 0x507 = 1287, both plausible as a size,
  an index or an offset rather than as debris.

- [ ] [BUG][P0] The guest reaches no CLI prompt on roughly one CI run in two, and
  it is ONE defect with several faces, not several flakes. Every capture is a
  whole-session stall: the tests that report it differ only by which one happened
  to open the session first, so the battery that goes red is arbitrary.

  **STATUS (2026-11-17): the `/boot` face is root-caused, FIXED and CONFIRMED** by
  five consecutive fully green 19-job CI matrices with no `init_no_sysinit`
  (6c822fc5, d39236c2, 082f9273, 1551ac48, c6d36c19). The 15 s `fs reply timed
  out` of the fifth face below is root-caused and fixed too. This item stays open
  for the QEMU crash (the SECOND face below), which is not a guest defect but
  still costs a battery whenever it fires. Across the 47 failed CI jobs since 2026-10-17 it appears only as
  `init_no_sysinit` (runs 39147940193 and 40760260513, both `wasm3_smp`); none of
  the November failures is this face. Its recurrence signature is that panic,
  preceded by `[pm] spawn_path fs read failed: /boot/... (fs: path component or
  target entry does not exist)`.

  Two defects, both now addressed:

  1. **The retry was unbounded**, which turned the failure below into a
     14-minute silent hang (17,081 identical `spawn_path fs read failed` lines in
     one log, CPU pegged, no panic). Bounded in 73bb22af: init gives up after 512
     attempts and panics `init_no_sysinit` naming the reason (9424534f).
  2. **`/boot` stopped reading because the partition manager staged every
     forwarded transfer's request descriptor at offset 0 of ONE buffer**, while up
     to eight transfers were in flight and a backend reads the descriptor when it
     reaches the message. `/boot` (`block:ata:0p1`) and `/user`
     (`block:ata:1p1`) are both partitions, so both FAT drivers forward through
     it; a `/boot` read queued alongside `/user`'s bring-up reads was served with
     `/user`'s disk, LBA and destination borrow. fs_fat keeps a one-sector cache,
     and a lookup of `/boot/system/...` starts at the root-directory sector: once
     that read was crossed, "system" was not found, the lookup returned NOT_FOUND
     without loading another sector, and every later lookup hit the same poisoned
     cache entry -- 512 identical NOT_FOUNDs, then the panic. In all three
     captures `/boot` serves reads normally (device-manager loads its
     `/boot/system/devmgr/rules`, serial/keyboard/mouse/rtc spawn from
     `/boot/system/drivers`) until the line `[fat] fs.backend registered
     mount=/user`, and fails from then on. Fixed by giving each in-flight entry a
     fixed descriptor slot (`src/drivers/block/partition/inflight.zig`), pinned
     by `tests/unit/test_partition_inflight.zig`. The same crossing could send a
     WRITE to the other disk.

  The earlier reading -- "no `/boot -> ...` line anywhere in the session, so the
  mount never completed" -- was wrong: no boot prints that line, healthy or not;
  it comes only from `mount`. `/boot` was mounted and then misread.

  What the host test does not cover is the live timing: it pins the slot
  contract, not the race. The CI runs listed above are that confirmation.

  A SECOND face is **not a guest stall: QEMU itself crashed**. Two captures:
  run 39152571921 job 117749291333 (`filesystem`, `wasm3_smp`, last guest line
  `[pci-bus]   bar4 m64 00000000 size 16384 pf`) and run 43884154722 job
  133357830940 (`language-runtimes`, `warp_smp`, last guest line `[pci-bus]
  bar2 m32 81082000 size 4096`). Both were reported as "the guest was still
  running when it was sampled: a stall ... (qemu then exited with code -11
  during the stall dump)", and both carry `[stall-dump] monitor unavailable:
  [Errno 32] Broken pipe` on the dump's FIRST command -- a read-only `info cpus`
  sent before any NMI. A closed monitor socket there means QEMU had already
  exited, with SIGSEGV (-11), before the harness touched it. `boot_diagnosis`
  counted the attempted dump as having provoked the exit and reported a guest
  stall that never happened; it now counts only a dump QEMU answered, and reports
  such an exit as the cause.

  Open, as a lead rather than a finding: both crashes land while pci-bus is
  SIZING BARs (`pci_probe_bar_size`), which clears a function's memory or I/O
  decode and writes all-ones to the BAR while other vCPUs run, so QEMU re-lays
  out its memory map under MTTCG. The VGA function's framebuffer BAR is skipped
  (`pci_bar_is_console`), but its MMIO BAR2 is sized with memory decode off,
  which drops the framebuffer's decode too. The battery jobs now keep QEMU's
  core dump and symbolize it through Ubuntu's debuginfod (QEMU 8.2.2 on the
  runners): a crash shows up as a `QEMU crashed:` annotation, the backtrace in
  the `Backtrace QEMU crashes` step, and the core in the `qemu-crash-*`
  artifact. Read that backtrace before changing the guest.

  The stall dump's own NMIs (`monitor.hmp("nmi")`, twice) can still take a
  wedged QEMU down mid-dump; `boot_diagnosis` then names the stall and mentions
  the exit, which is correct for that case. Of the 17 `monitor unavailable`
  lines seen while investigating the first face, how many were QEMU already
  dead rather than killed by the dump is not known: the verdict could not tell
  them apart before.

  Faces seen so far, all on the same code:
  - `warp_smp`: `FAIL: calculator did not fully initialise`. The calculator is not
    involved -- the log's last line is `[net-stack] tls: no CA trust store` and
    nothing after net-stack is ever spawned (no `gfx-smoke`, no `Calculator`, no
    `cli`). Runs 32625904585 (`main` at 78018f8191) and 32634831416.
  - `boot-and-init`: `ERROR: setUpClass ... RuntimeError: CLI prompt not detected`
    (`tests/test_init_smoke.py:24`). Run 32636373451. This is the capture that
    carries a `[stall-dump]`; see the wedge item below. Seen again on run
    39046230087 (`wasm3_smp`), where the SAME tree passed that battery on a later
    run -- so the arbitrariness is confirmed on one commit rather than inferred
    across several.
  - `networking`: `ERROR: setUpClass ... RuntimeError: CLI prompt not reached`
    (`tests/test_net_stack_udp_echo_e2e.py:43`, run 32636373451) and
    `test_host_resolves_localhost` timing out for 120 s on its FIRST prompt wait
    (`tests/test_net_stack_dns_resolve_e2e.py:40`, run 32634831416). Neither is a
    DNS or UDP defect: both fail before their subject matter runs.

  An ERROR in `setUpClass` and an assertion failure are different animals, and
  the distinction is the fastest triage available: `setUpClass` failing means the
  session never came up, so the named test is a bystander. Read the battery name
  as "which suite drew the short straw", never as the subsystem at fault.

  Attribution is settled and is worth stating because it looks like a regression
  from the scheduler work: PR #18 was DOCUMENTATION ONLY, and `warp_smp` went from
  passing on PR #17's merge to failing on #18's. The trigger is runner timing.

  The mechanism is the wedge item below, whose second cause now has a persistent
  signature again. Fix that; this item is the symptom's index.

  Rate, on four CI runs whose kernels are identical in every respect that could
  matter: `warp_smp` failed, failed, passed, failed. The battery that reports the
  stall moves between runs; the stall itself is close to a coin flip.

  Where to look for evidence, because the arms are not equivalent: only the
  BATTERY tests produce a `[stall-dump]`, because the dump comes from the Python
  framework's stall handling. The `warp_smp` build+boot arm runs the plain
  `run-qemu-test` halt check, so it reports `FAIL: calculator did not fully
  initialise` and nothing else -- three captures of it carry no thread state at
  all. Chase this through `boot-and-init` or `networking` failures, not through
  `warp_smp`, however tempting its name is.

  Reproduces on CI and probably not on an Apple Silicon box: QEMU there runs
  `thread=single`, which masks memory-ordering races. Validate on Linux x86 with
  `-smp 4` over repeated boots.

  A FIFTH face, and the first one that is not silence: the session stays fully
  alive and the boot spins on a filesystem read it can never complete. Two
  captures, both `warp_smp`, on `feat/vfs-tmpfs-root`:

  - Local (Linux, TCG, `-smp 4`), `boot-and-init`: 20,449 consecutive
    `[pm] spawn_path fs read failed:` lines, first for
    `/boot/system/drivers/fs_wfs.wap` immediately after `[fat] fs.backend
    registered`, then for `/boot/system/services/sysinit.wap` forever. The
    thread table is HEALTHY -- 27 live, 22 blocked on their own endpoints,
    `stranded(ready,no-rq)=0`, no `[diag]!    refused`, every `wait=select:`
    line `q=0`. So none of the four causes above is present. init (tid=2) is
    READY on a run queue with `disp=874454` and `ticks=3781`: it is not stuck,
    it is retrying.
  - CI run 33436808726 job 99635195798, `filesystem`: 14,829 of the same line,
    and this one carries the cause immediately before the first failure --
    `[pm] fs reply timed out; the filesystem never answered`
    (`PM_FS_REPLY_TIMEOUT_MS`, 15 s) on `/boot/system/drivers/serial.wap`, while
    volume-manager was probing a GPT on `block:virtio-blk:40`.

  So the symptom's shape is: ONE filesystem read gets no answer, and the caller
  retries the spawn forever at full speed. That the local capture reaches the
  same storm WITHOUT a timeout line means at least one fast failure path gets
  there too, which is why the log line now reports which of its four outcomes
  fired and, for `FS_IPC_ERROR`, the backend's packed code
  (`pm_fs_read_blob_for_spawn`); before that every one of those 20,449 lines was
  the same unattributable string. Take the next capture with that in hand rather
  than re-deriving it.

  The NOT_FOUND storm of this face is the crossed-descriptor misread in STATUS
  above, and the retry is bounded since 73bb22af. The 15 s
  `fs reply timed out` on `serial.wap` was a separate defect, a DEADLOCK between
  the process manager and the partition manager, now fixed. The process manager
  reads a module for a spawn synchronously, and that read is forwarded by the
  partition manager. The partition manager probed the arriving virtio-blk disk
  on its root task and registered each partition under the `block` class with a
  synchronous call to the process manager, blocking the whole process. Each
  waited on the other until the process manager's 15 s fs timeout broke the
  cycle: every boot with a GPT virtio-blk disk attached lost 15 s and failed the
  `serial` spawn once (twice per `filesystem` battery, both runtimes, every
  run). The registration is now asynchronous (`driver.ClassRegister`, finished
  on the partition manager's message loop), and
  `test_partition_manager_disk_arrival` asserts that no fs read times out while
  the disk is probed (Regression: 2026-11-17-partmgr-probe-blocks-on-pm). The
  probe's disk IDENTIFY and sector reads are still synchronous; that is bounded
  because they wait only on the disk itself (the TODO on `drainArrivals`).
- [ ] [BUG][P1] `test_virtio_net_notify_e2e` (the `notify rx=` / RX-frame-notify
  case) fails intermittently, roughly 1 run in 5: the guest stays alive and
  reaches `arp sent`, then no `notify rx=` arrives, so it fails as an assertion
  rather than a timeout. Distinguish it from the whole-session stalls, where
  everything stops and the test ERRORs instead.

  The cause is known, so this is a scheduling question rather than an
  investigation: the net-stack-to-driver framing is still legacy per-frame IPC
  with `tx_slots[4]` and drop-on-`ERR_MEM` under burst, not the ring transport
  (see the owner-push wire-protocol item under Networking, which is the real
  fix). Until that lands the test is expected to flake.

  If bisecting it anyway: **use separate build directories and do not `git
  stash`.** A previous attempt was unsound because a stash silently did not
  take, so both arms ran identical code and the result meant nothing.

- [ ] [BUG][P0] Confirm the whole-session wedge stays fixed. It has had FOUR
  causes, each fixed, and finding each only because the previous one was gone is
  why this item is never closed on a green run. The fourth was diagnosed and fixed
  on 2026-08-23 and needs the confirmation runs described at the end.

  1. `46bd8b5d26` -- a READDIR's terminating `FS_IPC_RESP` was refused for a full
     relay queue and dropped, stranding fs-manager and, behind it, the client and
     every later test in that session. Replies on both sides of the FS chain now
     retry rather than drop. Its signature is a `[diag]!    refused` line.
  2. The running-elsewhere guard duplicated in `sched_enqueue_thread_from`, which
     marked a thread READY and returned without leaving a claim, so nobody owed
     the enqueue. Same stranding as the `cpu_sched_enqueue` half fixed in
     `8c063c62f3`, on the second entry point. Its signature is
     `stranded(ready,no-rq)>0` plus a `[sched] enqueue current` line carrying
     `caller=`, which is the field that distinguishes the two copies.
  3. Select-set readiness was edge-triggered: `ipc_select_wait` consulted only
     the single-slot `ready_ep` latch, so a send that landed before
     `ipc_select_add` registered the watcher raised no signal at all, and two
     signals before a wait collapsed into one. Either way the message stayed
     queued on an endpoint nobody was told about and its owner parked until an
     unrelated later send re-armed the set. The wait now scans the watched
     queues first, which makes the queues the authority. Its signature is a
     blocked thread whose `wait=select:` line shows a watched endpoint with
     `q>0` (CI run 32009665809: fs-fat parked on `ep:54(q=1)` holding
     fs-manager's `type=0x420`, wedging the boot before the CLI).
  4. `sched_wake_thread`'s claim-lost arm marked the target READY and returned
     without leaving a CLAIM. When `sched_wake_claim_enqueue` reports that the
     completion path owns the enqueue, that only holds while the completion path
     has not yet made its decision; once it has -- it clears
     `blocking_transition`, takes the token, reads the state, sees BLOCKED and
     correctly declines to enqueue a blocked thread -- the mark lands after the
     last thing that would have acted on it. A mark is not a message, which is
     the identical defect the enqueue-current path in `cpu_sched_enqueue` already
     carried a comment about, fixed the same way: publish `sched_owe_enqueue`
     alongside the mark. Its signature is a persistent `stranded(ready,no-rq)`
     whose `[diag]   ready_by=` line names `sched_wake_thread`.
  5. A timed wait could lose its deadline (2026-11-17). `sched_event_wait` arms
     the deadline and only afterwards marks the thread BLOCKED, and a
     `sched_timeout_check` on another CPU inside that window cleared the RUNNING
     thread's deadline as stale, so the thread parked with no deadline at all.
     The process manager arms a 50 ms poll on every idle pass and answers
     `PROC_IPC_WAIT` only from that poll, so a CLI waiting on an exited child
     hung until some unrelated message woke the process manager, and in a
     quiet session none came (CI runs 44034393608, `test_vfs_root_mount`, and
     43863404554, `test_app_churn`). The scan now keeps a live thread's deadline
     and clears only a dead slot's. Its signature is a thread parked in
     `ipc_select_wait`/`sched_event_wait` on a TIMED wait whose `disp` does not
     move across the dump's samples while the CPUs keep dispatching; for the
     process manager, a CLI whose last send is `type=0x201` (`PROC_IPC_WAIT`) to
     `ep:5` beside a ZOMBIE child. Pinned by `tests/unit/test_sched_event.c` V18.

  What would settle this: several consecutive green full-suite runs with no
  `[diag]!    refused` line, no `stranded(ready,no-rq)` that PERSISTS across the
  dump's samples, and no parked select waiter watching a `q>0` endpoint. Each
  marker names one of the three causes, so a recurrence says immediately which
  mechanism came back.

  Persistence is the whole test for the second marker, not a refinement of it. A
  single sample reporting `stranded=1` is normal: an enqueue claim published but
  not yet settled looks identical to a stranded thread, and the dump takes its
  samples ~1 s apart. Run 32009665809 shows exactly that -- `stranded=1` then
  `stranded=0` on a healthy guest. The real one held across all three samples
  while the thread's `disp` never moved.

  That test is now MET, in run 32636373451 (`boot-and-init`, WARP SMP):

      live=28 ready=3 blocked=21 stranded(ready,no-rq)=1 running-unclaimed=2
      [diag]! tid=46 pid=37 gfx-compositor st=ready rsn=- rq=0 wake=0 btrans=0
              ev=0 cpu=2 ticks=4 disp=1241

  Both lines are IDENTICAL in all FIVE samples: the strand persists and
  gfx-compositor's `disp` never leaves 1241, so it is not an unsettled claim. The
  thread is READY, on no run queue, with no wake token (`wake=0`) and no blocking
  transition (`btrans=0`) -- nothing owes it an enqueue, so nothing will ever
  perform one. Behind it sysinit parks on `endpoint:84` for a reply to its
  `type=0x209 req=4` sent to `ep:5`, and the boot never reaches the CLI.

  The other two causes read CLEAN in that capture, which is what points at the
  second: no `[diag]!    refused` line anywhere, and no parked select waiter
  watching a `q>0` endpoint (every `wait=select:` line shows `q=0`).

  What is NOT established: which site left the strand. The capture does carry an
  `[sched] enqueue current ... caller=ffffffff802229ef` line, which is the field
  that distinguishes the two copies of the running-elsewhere guard -- but it names
  `tid=18`, not the stranded `tid=46`, so it does not attribute this strand and
  must not be read as if it did. Resolving that caller address needs the `nm`
  output of the CI build's `kernel.elf`, which the run does not retain; a local
  `-smp 4` reproduction on Linux x86 is the way in.

  Start from `thread_t::enqueue_owed` and the claim protocol in
  `sched_wake_claim_enqueue` / `sched_settle_deferred_enqueue`: a thread that is
  READY with `wake=0` and `enqueue_owed` clear is precisely the "a mark is not a
  message" failure those were written to close.

  The dump now reports that field as `owed=` on every thread line, and two further
  captures have read it. Both say `owed=0`:

      run 32637549686, scheduler-and-ipc (bystander: test_work_stealing)
      [diag]! tid=46 pid=37 gfx-compositor st=ready rq=0 owed=0 wake=0 btrans=0
              ev=0 cpu=0 ticks=3 disp=1223            -- identical in 4 samples

      run 32637549686, language-runtimes (bystander: test_hello_as)
      [diag]! tid=46 pid=37 gfx-compositor st=ready rq=0 owed=0 wake=0 btrans=0
              ev=0 cpu=2 ticks=2 disp=679             -- identical in 5 samples

  ESTABLISHED by those two plus the earlier one: the strand is always the SAME
  thread -- gfx-compositor, tid=46, pid=37 -- across three captures in three
  different batteries; it is READY, on no run queue, with no wake token AND no
  owed enqueue; and `disp` never moves across a capture's samples, so it is not an
  unsettled claim caught mid-flight. Nothing owes it an enqueue, so nothing will
  ever perform one.

  CORRECTED, and the correction matters more than the original claim: the strand
  does NOT by itself wedge a session. Run 32640235473 (`networking`, on
  c62da74c64) reports the identical strand in two dumps -- `disp=31` and `disp=47`
  -- with ZERO `setUpClass` errors and 85 `wamos>` prompts in the log. That session
  booted and ran its suite with the compositor already stranded, failing only on
  two ordinary assertion flakes (`test_lwip_arp_roundtrip`, the documented ~1-in-5
  tx_slots framing case, and `test_link_down_up_preserves_netif`).

  So the strand is necessary but not sufficient, and that resolves the shape of the
  whole symptom: the compositor is stranded EARLY and fairly often (`disp` in the
  30s-40s), and whether the session wedges depends on whether anything waits on the
  compositor before the test's prompt. A battery that never touches graphics
  finishes; one that does, stalls. That is why the failure moves between batteries
  and why it looks like a coin flip.

  Do not write "the strand causes the stall" again without a capture showing a
  waiter on the compositor -- an earlier revision of this entry did, reasoning from
  four correlated captures with no counter-example. Run 32640235473 is that
  counter-example.

  REFUTED, and recorded because the refutation is the useful part. Two mechanisms
  have been proposed; neither survived.

  1. The claim consumers (`sched_settle_deferred_enqueue`,
     `sched_sweep_owed_enqueues`) take the claim before validating and destroy it
     when the validation fails. THIS WAS REFUTED IN ERROR AND IS THE LIVE
     SUSPECT -- see the correction below. The refutation argued that everything
     downstream enqueues unconditionally, which is true of the DISPATCH exits (the
     `PROCESS_RUN_BLOCKED` branch enqueues on READY and even repairs a
     still-RUNNING legacy yielder; the yield branch enqueues with only an
     `is_idle` guard) and false of the consumers themselves, which is where the
     debt is destroyed. Refuting a mechanism by checking the wrong code path is
     the single most expensive mistake made in this investigation.
  2. An aborted dispatch. `dispatch_done` never re-enqueues, and every path
     reaching it has already had the thread unlinked, so an abort does leave
     exactly the captured state -- demonstrated on the host by
     `s_aborted_dispatch_leaves_its_thread_reachable`, which measures
     `state=1 on_rq=0 owed=0 wake=0`. But the `SCHED_DEBUG_DISPATCH_LEFT_STRANDED`
     tripwire added for precisely this did NOT fire in run 32640235473, which
     carries the strand. Reproducing a state is not the same as being its cause.

  DIAGNOSED AND FIXED, 2026-08-23, in three steps each of which needed the
  previous one's instrumentation. The chain is recorded because two hypotheses
  were refuted along the way and the refutations cost less than the guesses would
  have:

  1. `owed=` on every thread line said the strand was owed nothing, ruling out a
     dropped hand-off.
  2. `SCHED_DEBUG_DISPATCH_LEFT_STRANDED` said `rc=7` -- the NORMAL dispatch exit,
     via `PROCESS_RUN_BLOCKED` -- with no enqueue ever attempted (every skip
     reason logs on its first hit, and none did). So the promotion happened
     outside the dispatch, after that branch had read BLOCKED and correctly
     declined.
  3. `thread_t::ready_by` named the promoter outright:
     `ready_by=ffffffff80227a12 (sched_wake_thread)`, on the ata driver's thread
     at `disp=85`, identical across four samples.

  That is cause 4 in the wedge item above, and the fix is one line:
  `sched_wake_thread`'s claim-lost arm now publishes `sched_owe_enqueue` alongside
  its READY mark, which is what the enqueue-current path in `cpu_sched_enqueue`
  has always done for the same reason. Pinned by "a wake that declines to enqueue
  left a claim rather than only a mark" in `tests/unit/test_process_lifecycle.c`,
  red before the fix and green after.

  READ THE TRIPWIRE CAREFULLY, because it has a known false positive and an
  earlier revision of this entry over-read it. It samples at `dispatch_done`, so a
  waker on another CPU that promotes a thread and enqueues it a moment later is
  seen as READY-and-unqueued in between and reported. Counts therefore OVERSTATE
  strands: one capture reported three hits of which only one matched the dump's
  persistent strand. The real signal is the dump's `[diag]!` line holding across
  every sample with `disp` frozen -- a tripwire hit alone proves nothing. The
  claim that the strand "fires several times per boot" came from reading the
  counts as strands and is withdrawn.

  CORRECTION, 2026-08-23, and it reinstates suspect 1. The strand that survives
  the boundary repair names a third promoter:

      [diag]! tid=31 pid=22 ata st=ready rq=0 owed=0 wake=0   (four samples)
      ready_by=ffffffff80226d91 (sched_mark_ready_if_live)

  All THREE callers of `sched_mark_ready_if_live` pair it with
  `sched_owe_enqueue` -- the two enqueue-current arms in `cpu_sched_enqueue` and,
  since 1e46fac0aa, `sched_wake_thread`'s deferral arm. A thread promoted by that
  function therefore always has a debt published. Observing it with `owed=0`
  means the debt was published and then DESTROYED by a consumer that did not act
  on it, which is suspect 1 above.

  The mechanism, end to end: a waker marks the thread READY and owes the enqueue
  (correct); a consumer takes the debt -- `sched_take_owed_enqueue` exchanges it
  to 0 and decrements `g_enqueue_owed_count` -- and then finds the thread
  momentarily not enqueueable (RUNNING on another CPU, or already queued) and
  returns; the thread later settles as READY with no debt, no token and no queue.
  Nothing can recover it, because the sweep's own gate is the counter the
  consumer just decremented.

  READ THIS BEFORE TRUSTING ANY NEGATIVE BELOW. Two independent reviews found that
  the reasoning in this entry rested on inferences that are not sound, and the
  errors matter more than the conclusions did:

  1. EVERY "the tripwire never fired for X" and "no skip line ever names X" claim
     is void. `sched_debug_note` rate-limits on a GLOBAL per-event counter and logs
     only at powers of two (`sched_thread.c`, `sched.h`), so with 13-28 hits per
     boot roughly six print. "Never printed" was never "never happened", and a
     victim-specific hit is unlikely to be among the six. `SCHED_R_STALE` was
     "ruled out" on exactly this basis and is NOT ruled out.
  2. The kernel is built with NO `-O` flag, i.e. -O0 (`scripts/buildgen/toolchains.py`,
     the `common` flags of the `kernel` profile), so nothing is inlined and every static function has its own
     out-of-line symbol. The hedge that a promoter was "consistent with either
     after inlining" was false. Worse, FIVE distinct READY-promotion sites live
     inside `process_schedule_once_impl` and symbolize to that one name; the
     recorded OFFSET discriminates them and was ignored in favour of the symbol.
     `0x...80222ada` resolves locally to the `thread_set_state(READY)` call in the
     PROCESS_RUN_BLOCKED completion path -- a site whose next instructions DO call
     `sched_enqueue_thread`. Re-resolve against the CI `kernel.elf` before acting,
     since the layouts differ.
  3. `ready_by` structurally cannot name a stranding site of the "already READY,
     then nobody enqueued" shape: `thread_note_ready_by` is only called when the
     state actually CHANGES, and `sched_mark_ready_if_live` returns 1 without
     touching it for a thread already READY. So it names the earlier, innocent
     promoter. The "decisive experiment" of watching `ready_by` move after
     changing `process.c:928`/`:3537` was therefore invalid -- neither site writes
     READY, so it could not move even if those were the bug.
  4. `kpanic_symbolize` has no upper bound on a match, so any higher-half garbage
     resolves to a confident function name. At least one quoted value
     (`0x...80227a12`) is mid-prologue and cannot be a return address. Validate a
     `ready_by` as a post-call address before using it as evidence.
  5. "Persistent across all samples with `disp` frozen" does NOT distinguish a
     permanent strand from a pick -> abort -> re-enqueue loop: `dispatch_count` is
     incremented only after `context_switch_high` returns, so an aborting loop
     leaves `disp` frozen too. A livelock and a strand need different fixes.

  The two-site hypothesis (`process.c:928`, `:3537`) is REFUTED, by the seq-cst
  total order: both mark READY BEFORE calling `sched_wake_claim_enqueue`, so a
  claim that returns 0 guarantees the completion path observes both the token and
  READY, and `process.c:2601` tests `state == READY` OUTSIDE the token branch and
  enqueues. It is rescued. Corroborating: that family would leave `wake_pending=1`
  and every capture shows `wake=0`, and its `ready_by` would name
  `process_wake_waiters`/`process_set_ready`, never observed.

  TWO LIVE CANDIDATES, both of which produce the captured state exactly. Both are
  now INSTRUMENTED, and candidate A is no longer a hypothesis -- see the two
  entries after this list:

  A. An unlink-then-drop. `cpu_sched_pick_next` and `cpu_sched_steal_pick` unlink
     the thread and clear `on_rq` BEFORE the caller holds any claim; then
     `process.c` returns `SCHED_R_STALE` on a failed `dispatch_ref` CAS without
     re-enqueueing, and the neighbouring comment claiming "nothing has been touched
     yet" is false. Same shape on the steal/owner-gone exit. Neither path counts or
     logs anything.
  B. An enqueue attempted and skipped. If the promoter really is the
     PROCESS_RUN_BLOCKED completion path, the enqueue two instructions later must
     have declined, and the candidates are enumerable in `cpu_sched_enqueue`: idle,
     bad prio, non-READY, `on_rq` already set, and the double-link bail, which
     releases `on_rq` and returns -- yielding READY, rq=0, owed=0 exactly.

  THE DISCRIMINATOR NOW EXISTS, 2026-08-23, and reading it is the next step. Three
  pieces, all in place:

  1. Per-thread run-queue forensics on `thread_t`: `rq_enq_result` (the outcome of
     the last enqueue attempt), `rq_link_count` (times this thread was actually
     linked), `rq_unlink_site` (who last released `on_rq`) and `rq_enq_by` (the
     call site of that attempt, carried in through the new
     `cpu_sched_enqueue_from`). The stall dump prints them for a strand as
     `enq= links= unlink= enq_by=`, beside `ready_by=`.
  2. A counter and a one-shot log at each of the two formerly blind exits in
     `process.c` -- `SCHED_DEBUG_DISPATCH_DROPPED_SLOT_LOST` (the `dispatch_ref`
     CAS failed) and `SCHED_DEBUG_DISPATCH_DROPPED_STEAL_REAPED` (the stolen
     thread's owner was gone). The `slot claim lost` line carries the OBSERVED
     `ref=` value, which separates "another CPU raced this pick" (1, DISPATCH) from
     "a reaper is tearing the slot down" (2, FROZEN).
  3. Every tripwire's running total on one line in the stall dump
     (`[diag] sched counters: ...`), printed even when zero. This is what makes a
     negative reading mean anything: the per-event logs suppress roughly four hits
     in five, and four conclusions in this entry were drawn from absent log lines.

  How to read a capture: `links>0` with `unlink=pick_next`/`steal` is candidate A
  and points at the dispatch exits. `enq=skip:*` is candidate B and names which
  guard in `cpu_sched_enqueue_from` declined -- `skip:double-link`,
  `skip:already-queued`, `skip:non-ready`, `skip:bad-prio`, `skip:idle`.
  `links=0` cannot be reached by candidate A at all. `enq=deferred` means a claim
  was published, which `owed=` then says whether anything still holds.

  Pinned by the X1-X7 cases in `tests/unit/test_sched_runqueue.c`: that the two
  histories read differently, that each refusal outcome is distinct from every
  other, that the record describes the last attempt rather than the last failure,
  that each picker and remover stamps its own site, and that re-init clears the
  record. All seven were mutation-checked against four deliberate breakages of the
  recording and each one caught its mutant.

  DO NOT ATTRIBUTE A REGRESSION FROM BATTERY COUNTS. Not because the counts are
  noise -- they are not -- but because they are a weak, probabilistic OBSERVABLE of
  a deterministic race, and reasoning from them the wrong way has already misled
  once in this investigation.

  The mechanism below either lands on a thread's last enqueue or it does not, and
  that depends on interleaving. So a battery is red when the race lands somewhere
  fatal and green when it lands somewhere survivable -- the same code, the same
  bug, a different interleaving. Calling a green battery a "flake" or saying it
  "flipped" describes the measurement and hides the cause.

  What follows for attribution, and it is the important part: a change that alters
  the PROBABILITY of hitting the window is a real regression, and comparing run
  counts cannot detect one. The last eight runs on this branch were red at 1, 2, 3,
  3, 2, 4, 3 and 4 jobs, several on documentation-only commits; run 32663402965
  rerun on the IDENTICAL commit gave 4 then 3. Two runs cannot distinguish p=0.3
  from p=0.4, so "the rerun gave fewer failures" is not evidence of no effect. It
  is not evidence of anything.

  Measure the RACE, not the outcome. That is what the counters are for:
  `dispatch-dropped-slot-lost` and `dispatch-left-stranded` count the event itself,
  per boot, and they are comparable across commits in a way battery counts are not.
  Compare those (and the persistent red SET, and the failure SIGNATURE -- here
  `setUpClass` errors with no panic, fault or invariant failure anywhere) rather
  than how many jobs went red.

  AND HERE IS THE SAME MISTAKE THIS ENTRY KEEPS MAKING, caught this time before it
  was acted on. The change that added those counters has one behavioural edit,
  `thread_reset_slot`'s claim restore, and the captures report
  `thread-reap-refused=0` / `owner-reap-leftover=0`. Reading that as "the changed
  path never ran, so it cannot have moved the race probability" is WRONG: those
  zeros have two explanations, and the second is the fix working. Under the old
  code a refused reset leaked FROZEN, and `thread_reap_owner` then burned all 64
  passes and reported a leftover -- so `owner-reap-leftover=0` is exactly what a
  working fix produces, and it does not distinguish that from a cold path.

  What IS established: no reap is currently giving up, so no slot is being leaked.
  What is NOT: whether returning those slots and threads to circulation changes how
  often the dispatch race below is hit. The fix can only make reaps SUCCEED where
  they previously gave up, which puts more live threads in front of the picker, and
  that is a plausible way to move the probability. It is untested, and these
  counters cannot test it -- the honest comparison needs
  `dispatch-dropped-slot-lost` per boot measured across several runs on each side.

  RESOLVED, 2026-08-23, by the first capture read through the new fields (CI run
  32663402965, four QEMU batteries red). Candidate A is CONFIRMED and candidate B
  is REFUTED, and for once both by positive evidence rather than by log silence.

  Every strand in that run, paired with its own forensic line:

      tid=46 pid=37 gfx-compositor || enq=linked links=818 unlink=steal
      tid=46 pid=37 gfx-compositor || enq=linked links=517 unlink=steal
      tid=46 pid=37 gfx-compositor || enq=linked links=491 unlink=steal
      tid=31 pid=22 ata           || enq=skip:already-queued links=133 unlink=pick_next
      tid=31 pid=22 ata           || enq=linked links=189 unlink=pick_next

  `links` is 133-818 and never 0; `unlink` is always a picker, never an enqueue
  guard. `links=0` is the candidate-B signature and appears nowhere. The counters
  line settles the rest without relying on any absent log line: `double-link=0`
  (B's prime suspect never fired at all), `bad-prio=0`, `enqueue-idle=0`,
  `ghost-head=0`, `init-on-queued=0`.

  And the exit is named. `dispatch-dropped-slot-lost` is non-zero in every boot
  (1-2), `dispatch-dropped-steal-reaped` is 0, and its log line carries the
  observed claim value:

      slot claim lost tid=46 owner=37 state=1 ref=1 cpu=0
      slot claim lost tid=31 owner=22 state=1 ref=1 cpu=1

  `ref=1` is THREAD_SLOT_DISPATCH on every single line -- another CPU racing the
  same pick, never a reaper (which would read 2, FROZEN). The victim set
  {10, 20, 24, 31, 46} is a superset of the strand victims {31, 46}.

  THE INTERLEAVING, and it is provable from the source rather than inferred. Every
  re-enqueue in the result handling (`process.c:2640`, `:2653`, `:2687`) runs
  BEFORE `dispatch_done` releases `dispatch_ref` (`:2695`, `:2696`). So for a
  winner A and a second CPU B:

    1. A finishes its dispatch and RE-ENQUEUES the thread (2640/2653/2687).
    2. B picks it -- it is linked and READY -- so B's picker unlinks it and
       releases `on_rq`.
    3. B CASes `dispatch_ref` from FREE and LOSES, because A has not reached 2696
       yet. B returns SCHED_R_STALE and drops the thread without re-enqueueing.
    4. A stores FREE and returns. Its enqueue already happened, at step 1.

  Nothing enqueues the thread again: READY, on no run queue, owed nothing, no wake
  token. The window is exactly the instructions between A's enqueue and A's claim
  release, which is why the strand is rare, why it lands on different victims, and
  why `unlink` names both pickers (gfx-compositor via `steal`, ata via
  `pick_next`).

  CONFIRMED TWICE, independently. The rerun of the same commit reproduced the same
  reading on different boots with different numbers -- `enq=linked links=2148
  unlink=steal`, `links=1481 unlink=steal`, `links=356 unlink=steal`,
  `enq=skip:already-queued links=66 unlink=pick_next`. Never `links=0`, never an
  enqueue guard. Two independent captures agreeing on the discriminator is what
  this entry has lacked at every previous stage.

  Why the exit fires far more often than it strands: steps 1-3 are survivable
  whenever the thread receives a later wake, which re-links it. tids 10, 20 and 24
  took this exit and did NOT end stranded. It is fatal only when it lands on the
  last enqueue a thread was going to get -- the same "necessary but not
  sufficient" shape already recorded for the strand overall.

  WHAT THE FIX MUST DO, and the trap in it. Dropping at that exit is sound only
  when the CAS winner still has its own re-enqueue ahead of it, and the ordering
  above shows it may not. So the exit must re-enqueue (or publish a claim) for a
  thread whose owner is LIVE -- `sched_enqueue_thread` is the right call, being
  idempotent through the `on_rq` claim, refusing a non-READY thread, and deferring
  with a claim when the thread is still current somewhere. The live-owner condition
  is NOT optional: `ref=2` (a reaper) reaches the same exit, and re-enqueueing a
  dying owner's thread is the non-converging repair loop already measured at
  `dispatch_done` (the host suite did not terminate at all with that exclusion
  forced off). Owes its own red-first test; the existing "a lost slot claim strands
  a live owner's thread" case asserts the CURRENT behaviour and must be rewritten
  to assert the repair, not relaxed.

  The alternative -- release `dispatch_ref` BEFORE the result handling's enqueue --
  is worse and should not be reached for: the claim exists to keep the thread and
  process slots un-recyclable across exactly that handling.

  CANDIDATE A IS FIXED, 2026-08-28. The losing side of the `dispatch_ref` CAS now
  leaves an owed-enqueue claim for the thread its pick unlinked
  (`sched_owe_enqueue_for_dropped_pick`, called from the `SCHED_R_STALE` exit in
  `process_schedule_once_impl`), so the holder or an idle CPU's
  `sched_sweep_owed_enqueues` re-links it. It publishes the debt WITHOUT linking:
  the holder is still writing that thread's context, and linking from the loser is
  the variant that panicked with `rip` inside `g_threads` (see `sched_owe_enqueue`).
  Only a claim held by another DISPATCH owes anything; a FROZEN slot is
  `thread_reset_slot` mid-teardown, whose thread is meant to end unqueued.

  Evidence, all at `5ec6f59ef` on linux x86_64 with `-smp 4`:

      unit      s_a_lost_slot_claim_leaves_the_thread_reachable -- red before the
                fix (state=1 on_rq=0 owed=0), green after; whole host suite green
      tcg MTTCG battery scheduler-and-ipc 580s failures=1 errors=1 stranded=1
                -> 234s (documented shmem flake only) stranded=0, then 53s 7/7 OK
      tcg single  1738s failures=1 errors=4 stranded up to 3 -> 95s 7/7 OK

  The wall-clock collapse is part of the evidence: those runs were slow because
  sessions wedged and waited out timeouts.

  NOT closed by this, and the reason this item stays open: with the strand gone
  the sessions stop stalling, so no `[diag]` dump prints and
  `dispatch-dropped-slot-lost` becomes unobservable. "The race fired and was
  harmless" is therefore shown by the unit case, not by a capture. A CI run that
  dumps with `slot-lost>0` and `stranded=0` would close it.

  CORRECTION to "the strand is always the SAME thread -- gfx-compositor, tid=46,
  pid=37": run-dependent, not fixed. Local reproduction stranded `ata` tid=31 with
  no compositor strand at all under MTTCG, and `net-stack` tid=29, `ata` tid=31,
  `fs-fat` tid=32 AND gfx-compositor tid=46 under single-threaded TCG. A repair
  aimed at anything compositor-specific would be aimed wrong.

  CORRECTION to "`-smp 4` reproduction on Linux x86 is the way in", which is true
  but for the wrong reason: this is an INTERLEAVING race, not a memory-ordering
  one. The orderings are already correct (`__ATOMIC_ACQ_REL`/`ACQUIRE` on the CAS,
  `RELEASE` on the store), and it reproduces under `-accel tcg,thread=single`,
  where one host thread round-robins the vCPUs and no cross-thread reordering
  exists -- more often than under MTTCG, in fact. Single-threaded TCG cannot rule
  this class of bug out, and an apple-silicon host's silence is a probability
  difference, not a concurrency-model one.

  CANDIDATE A WAS DEMONSTRATED, 2026-08-23, with a LIVE owner and no race. Pinned
  by the case now named "a lost slot claim leaves the thread reachable" in
  `tests/unit/test_process_lifecycle.c`, which holds `thread_t::dispatch_ref` at
  `THREAD_SLOT_DISPATCH` before driving a real dispatch -- exactly what a second
  CPU that won the same pick, or a reaper mid-teardown, presents. Measured:

      state=1 on_rq=0 owed=0 wake=0 links=2 unlink=pick_next

  which is the CI signature field for field, with the owner still live and
  therefore never reaped. `cpu_sched_pick_next` had already unlinked the thread and
  released `on_rq`; the exit returns `SCHED_R_STALE` without re-enqueueing; nothing
  can recover it, because `sched_sweep_owed_enqueues` is gated on the global debt
  counter and this thread carries no debt.

  This SUPERSEDES, for this exit only, the note in
  `s_aborted_dispatch_leaves_its_thread_reachable` that calls the live-owner abort
  "not constructible from here". That note stands for the
  `SCHED_DEBUG_SET_RUNNING_EXITING` route it was written about.

  It also explains why `rc=7` on every `SCHED_DEBUG_DISPATCH_LEFT_STRANDED` report
  never contradicted candidate A: this exit returns BEFORE `dispatch_done`, where
  that tripwire lives, so it is structurally invisible to it. The test asserts that
  silence so it is a documented property rather than another negative read as
  evidence.

  What that does NOT settle: whether this exit is the mechanism behind the CI
  strands, only that it can produce them. The remaining work is one capture read
  through the new fields. A naive repair -- re-enqueueing at the exit -- makes the
  host case go green, and is NOT the fix to reach for: the same exit is taken for a
  slot a reaper has FROZEN, and re-enqueueing a dying owner's thread is the
  non-converging repair loop already measured at `dispatch_done` (the host suite
  did not terminate at all with the live-owner exclusion forced off). Any fix here
  needs the same owner-liveness condition.

  FIXED in the consumer, 2026-08-23, and it IS a real defect regardless of the
  above: `sched_settle_deferred_enqueue` now reads the
  state BEFORE taking the claim, so a thread that is momentarily not enqueueable
  keeps its debt for whoever can honour it. Pinned by "a consumer that declined to
  enqueue left the claim outstanding" in `tests/unit/test_process_lifecycle.c`,
  which publishes the claim through the real protocol (an enqueue refused because
  another CPU still names the thread) rather than by poking the field: red at
  `owed=0`, green at `owed=1`.

  Validate-first rather than re-publish-on-failure, deliberately. Re-publishing
  keeps a debt alive for a thread that is legitimately blocked, which leaves
  `g_enqueue_owed_count` non-zero and makes the sweep scan on every idle pass.
  Validate-first costs one thing instead: the state can change between the read and
  the exchange, so a claim may be taken for a thread that has just stopped being
  READY -- `cpu_sched_enqueue` re-checks and skips, a logged no-op rather than a
  lost wake.

  `sched_sweep_owed_enqueues` deliberately keeps take-then-validate. It is the
  DEFINITIVE resolver: it runs only when a CPU has nothing else to do, so it sees
  settled state rather than the transients the settle path meets the instant a
  dispatch ends, and something has to be able to retire a debt whose thread is
  never coming back. If a capture ever shows a strand whose debt the sweep
  discarded, that is the next thing to change.

  The boundary repair added in a83b9d4d35 is REVERTED to report-only, and the
  measurement is why: 28 firings in a single clean boot. A synchronous check at
  `dispatch_done` cannot separate "stranded" from "in flight" -- the only
  difference is elapsed time, and a waker that promotes then enqueues a statement
  later, or a stealer that has unlinked but not yet claimed, both present exactly
  that state. It also could not see the case above at all, since the final
  promotion happens outside any dispatch. The tripwire stays; it is what found all
  of this, and `rc` is the field that names the exit.

  CAUSE 4 IS FIXED AND A FIFTH WAS SUSPECTED, which is this item's usual pattern.
  The first post-fix capture (`graphics-and-vt`, on 1e46fac0aa, failing
  `test_tty_switch_stress_with_output_spam`) still shows a persistent strand --
  `stranded(ready,no-rq)=1` across five samples, tid=31 `ata`, READY, unqueued,
  owed nothing -- but the breadcrumb has MOVED:

      ready_by=ffffffff80222ada (process_schedule_once_impl)

  It is no longer `sched_wake_thread`, so that path is closed. The new promoter is
  the dispatcher itself. `SCHED_R_STALE` was suspected and is now RULED OUT: with
  the tripwire's owner resolution fixed it reports this case, and every one of the
  seven reports in a clean boot carries `rc=7`, the normal exit, not `rc=8`. The
  suspect text below is retained only to show what was checked:
  `thread->tid != picked_tid || thread->owner_pid != proc->pid` transits
  RUNNING -> READY and jumps to `dispatch_done`, which never enqueues. That is the
  aborted-dispatch mechanism demonstrated on the host by
  `s_aborted_dispatch_leaves_its_thread_reachable`, previously set aside as benign
  -- it was a SECOND cause, not a refuted one, and the note above that reads it as
  refuted should be read as "not the cause of the sched_wake_thread strand".

  The tripwire was blind to exactly that case -- no `[sched] dispatch left
  stranded` line appears anywhere in that run despite the strand -- because its
  exclusion consulted `proc`, the process the dispatch STARTED with. A STALE exit
  means the slot was recycled: `proc` is the old process, typically already ZOMBIE,
  while the thread belongs to a live one, so the report was suppressed for the one
  exit that needed it. It now re-resolves the owner from `thread->owner_pid`.

  And `dispatch_done` now REPAIRS the invariant rather than only reporting it: a
  thread that is READY, unqueued, owed nothing and whose live owner wants it
  runnable is handed to `sched_enqueue_thread`, which links it, defers it with a
  claim, or declines -- it cannot double-link. Justified by the invariant, not by
  knowing which exit produced it: a READY thread with a live owner is runnable by
  definition, so leaving it on no run queue is wrong however it got there. The
  report runs FIRST, because the repair publishes a claim and the tripwire tests
  for the absence of one.

  The live-owner exclusion on that repair is load-bearing, and verified rather
  than assumed: with it forced off, the host suite does not terminate at all
  (killed at 25 s against a normal 1.5 s), because a dying owner's thread is
  re-enqueued, re-picked, refused at `process_set_running` and repaired again. A
  repair that ignores the owner's state does not converge.

  What would confirm a fix, once that is done: several consecutive full-suite runs
  with no persistent `stranded(ready,no-rq)` in any dump. The strand is present in
  runs that still boot (it is fatal only when it lands on the last wake a thread
  was going to receive), so a green run proves less here than usual, and dumps are
  only emitted on failure -- so the confirmation has to be the absence of the
  marker in the captures that do appear, not the absence of failures.

- [x] [BUG][P1] `test_shmem_grant_revoke_pair` fails intermittently in the
  `scheduler-and-ipc` battery. OBSOLETE: the test and the apps it drove were
  deleted with the shmem subsystem, so the flake has no subject. Worth keeping
  the finding it produced, because it outlived its test: the failure was NOT the
  whole-session wedge. The 2026-08-16 thread dump showed no endpoint had refused
  a send (the wedge's signature) and cli was RUNNING rather than stranded, with
  the marker missing at the early-boot stage. Whatever it was, it is its own
  fault and still uncaptured.

- [ ] [DOCS][P3] Correct the eight commit messages in `fdd4472ef6..1c6bc236ec`
  whose "verified on both runtimes" gate lines actually name WARP twice. The work
  itself was verified; only the messages are wrong. A follow-up note commit is
  preferable to a history rewrite.

- [ ] [ENHANCEMENT][P2] Make the build configuration say what it is, or refuse.
  Two related traps, both of which have already cost a session by testing the
  wrong runtime:
  - `-DWASMOS_WASM_RUNTIME_*` on the command line LOSES to a `.config` already
    seeded in the build directory, because kconfig FORCEs the cached value
    afterwards. Consistent with the documentation, but the flag silently does
    nothing rather than erroring.
  - A build tree seeded from the base defconfig ends up with a `.config` that does
    not describe its own runtime (the cache retains the previous value). Trees
    seeded from a runtime-bearing defconfig are correct.

  Either make the explicit flag win, or fail the configure step when it disagrees
  with the cached value. Until then the only reliable check is the `runtime=` boot
  marker plus `nm` on the staged `kernel.elf`
  (`skills/wasmos-build-and-run/SKILL.md`).

- [ ] [TEST][P1] Give the host unit gate a per-test timeout. A corrupted wait
  list HANGS the gate instead of failing it -- demonstrated by the M-D mutant --
  and the scheduler suite has the same property, because nothing bounds an
  individual case. The consequence is worse than a slow gate: the bugs most
  likely to produce a corrupted list or a lost wake are exactly the run-queue and
  wait-list defects this suite exists to catch, so the suite converts a
  diagnosable red test into an indefinite stall with no indication of which case
  was running. A per-case alarm that reports the case name and aborts would make
  those failures readable.

- [ ] [TEST][P2] Investigate the `ps tree` flake under the 64-test CLI suite. It
  passes in isolation in ~12 s and the suite went green on a re-run, so it is
  order- or timing-dependent rather than broken. Uninvestigated; the value is in
  finding out whether it shares a cause with the other intermittent CLI-suite
  failures rather than in the case itself.
