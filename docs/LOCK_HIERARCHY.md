# Kernel Lock Hierarchy

This document defines the required acquisition order for every spinlock in
the WASMOS kernel.  Violating the order introduces deadlock cycles.  Every
new lock site must be checked against this hierarchy before merging.

---

## Locks Inventory

Paths are relative to `src/kernel/`. Names repeat across files: every lock here
is `static` to its file unless it is a struct member.

### Scheduler, processes, and IPC

| Lock                       | Location                           | Purpose                                                      |
|----------------------------|------------------------------------|--------------------------------------------------------------|
| `cpu_sched_t.lock`         | `sched_thread.c`                   | One CPU's ready queues                                       |
| `sched_event_t.lock`       | `sched_event.h`                    | An event's waiter list and signal state                      |
| `g_process_table_lock`     | `process.c`                        | Claiming a process slot, growing the table                   |
| `g_thread_table_lock`      | `thread.c`                         | Thread state changes, claiming a slot, growing the table     |
| `g_thread_join_lock`       | `process.c`                        | Joiner registration against thread exit                      |
| `process_t.runtime_lock`   | `process.c`                        | Entry into one wasm runtime (noirq)                          |
| `g_endpoint_table_lock`    | `ipc.c`                            | IPC endpoint table                                           |
| `g_select_table_lock`      | `ipc.c`                            | IPC select-set table                                         |
| `ep->lock`                 | `ipc.c`                            | One endpoint's queue, waiters, notify grants, offer counts   |
| `g_syscall_ipc_call_lock`  | `syscall.c`                        | Per-process `IPC_CALL` reply slots and issued request ids    |
| futex bucket lock          | `futex.c`                          | One hash bucket of futex entries                             |
| `g_user_mutex_lock`        | `user_mutex.c`                     | User mutex try-lock and unlock                               |

### Memory

| Lock                        | Location                          | Purpose                                                      |
|-----------------------------|-----------------------------------|--------------------------------------------------------------|
| `g_pfa_lock`                | `physmem.c`                       | Physical page frame allocator                                |
| `g_slab_lock`               | `slab.c`                          | Slab size classes                                            |
| `g_paging_lock`             | `arch/*/paging.c`                 | Page-table edits                                             |
| `g_request_lock`            | `tlb_shootdown.c`                 | The cross-CPU TLB shootdown request                          |
| `g_contexts_lock`           | `memory.c`                        | Memory-context list                                          |
| `mm_context_t.regions_lock` | `memory.c`                        | One context's region list                                    |
| `g_xfer_lock`               | `xfer_buffer/xfer_buffer.c`       | Transfer-buffer registry: objects, borrows, DMA state        |
| `g_window_lock`             | `device_window.c`                 | Kernel mappings of device register windows                   |
| `g_phys_map_lock`           | `phys_map.c`                      | `phys_map` window table                                      |
| `g_mmio_scratch_lock`       | `mmio.c`                          | The scratch mapping of single MMIO accesses                  |
| `g_linmem_slot_lock`        | `linmem_slots.c`                  | Linear-memory VA slots                                       |
| `g_arena_lock`              | `linmem_window_arena.c`           | Pinned-VA arena placements                                   |

### Runtimes and native drivers

| Lock                         | Location                 | Purpose                                                              |
|------------------------------|--------------------------|----------------------------------------------------------------------|
| `wasm_driver_t.lock`         | `warp_driver.cpp`        | Per-driver state; a spinlock guarding WARP module re-entrancy        |
| `g_warp_small_lock`          | `warp/shim.cpp`          | WARP small-object heap                                               |
| `g_pid_config_lock`          | `warp/shim.cpp`          | Per-process WARP configuration                                       |
| `g_member_alias_lock`        | `warp/shim.cpp`          | Aliases of a linear memory shared by several roots                   |
| `g_pid_maps_lock`            | `warp/link.cpp`          | Per-process side tables of the host calls                            |
| `g_overlay_lock`             | `warp/link.cpp`          | Windows placed over linear memory                                    |
| `g_mmap_lock`                | `warp/mem_utils_kernel.cpp` | WARP mapping entries (noirq)                                      |
| `Ring3LinmemMapState.lock`   | `warp/mem_utils_kernel.cpp` | One process's ring-3 linear-memory mapping (noirq)                |
| `g_ring3_linmem_lock`, `g_ring3_slot_chunk_lock` | `warp/mem_utils_kernel.cpp` | The table of those states, and its chunks     |
| `g_nd_heap_lock`             | `native_driver.c`        | Native-driver heaps                                                  |
| `g_nd_console_lock`, `g_nd_borrow_lock` | `native_driver.c` | Native-driver console, borrow table (noirq)                       |

### Services, devices, and interrupts

| Lock                                    | Location                                       | Purpose                                    |
|-----------------------------------------|------------------------------------------------|--------------------------------------------|
| `g_cap_lock`                            | `capability.c`                                 | Capability records                         |
| `g_pci_config_lock`                     | `pci_config.c`                                 | PCI configuration access                   |
| `g_subsystem_lock`                      | `subsystem_registry.c`, `wasmos_app.c` (one each) | Subsystem and app-type registration     |
| `g_trusted_keys_lock`, `g_allowed_lock` | `wasmos_app.c`                                 | Package trust tables                       |
| `g_pm_apps_lock`                        | `process_manager_spawn.c`                      | Process-manager app table                  |
| `g_kenv_lock`                           | `kenv.c`                                       | Kernel environment                         |
| `g_lock`                                | `pty_registry.c`                               | Pseudo-terminal registry                   |
| `g_serial_lock`                         | `serial.c`                                     | Serial output                              |
| `g_efi_rtc_lock`                        | `efi_rtc.c`                                    | EFI time services                          |
| `g_pool_lock`                           | `crypto/kernel_mbedtls.c`                      | mbedTLS allocation pool                    |
| `g_ioapic_lock`, `g_irq_lines_lock`, `g_msi_lock` | `arch/x86_64/{ioapic,irq_x86_64,msi_x86_64}.c` | IOAPIC registers, line routes, MSI vectors |
| `g_spi_lock`, `g_msi_lock`              | `arch/aarch64/{irq_aarch64,msi_aarch64}.c`     | SPI routes, MSI vectors                    |
| `g_gicd_lock`                           | `arch/aarch64/gic_aarch64.c`                   | Distributor words that several SPIs share  |

---

## Required Acquisition Order

An arrow reads "is held while acquiring". Never take a lock on the left while
holding one on its right. `process_t.runtime_lock` is outermost of all: it is
held for a whole wasm timeslice, and no interrupt handler takes it.

### Scheduler / IPC group

```
g_irq_lines_lock / g_msi_lock      (interrupt delivery sends IPC under them)
  └─ g_endpoint_table_lock

g_select_table_lock
  └─ g_endpoint_table_lock
       └─ ep->lock                 (then the table lock is released)
            └─ sched_event_t.lock
                 ├─ g_thread_table_lock
                 └─ cpu_sched_t.lock

g_syscall_ipc_call_lock
  └─ g_endpoint_table_lock

futex bucket lock
  └─ sched_event_t.lock

g_thread_join_lock
  └─ g_thread_table_lock
       └─ cpu_sched_t.lock         (thread_reset_slot → cpu_sched_remove_thread)

g_process_table_lock               (nests only the allocator, on table growth)
```

- `g_endpoint_table_lock` and `g_process_table_lock` are parallel roots: neither is
  acquired while holding the other.
- Two endpoint locks are never held at once.
- `g_syscall_ipc_call_lock` is never held across a send or a blocking receive.
- A wake changes the thread's state under `g_thread_table_lock`, releases it, and
  only then enqueues under `cpu_sched_t.lock`. Nothing takes
  `g_thread_table_lock` while holding a queue lock.
- Endpoint hangups are delivered after `g_endpoint_table_lock` is released.

### Memory group

```
g_contexts_lock
  └─ regions_lock
       └─ g_paging_lock
            ├─ g_request_lock      (TLB shootdown)
            └─ g_pfa_lock          (new page-table frames)

g_window_lock / g_mmio_scratch_lock
  └─ g_paging_lock

g_xfer_lock
  ├─ g_slab_lock                   (registry list nodes)
  └─ g_pfa_lock                    (object backing)

g_slab_lock
  └─ g_pfa_lock                    (slab_class_grow)
```

`g_contexts_lock` and `regions_lock` also nest `g_slab_lock`. `g_pfa_lock` is the
innermost memory lock: nothing that holds it may acquire any other lock, and it
must not log. The transfer-buffer revoke hook runs after `g_xfer_lock` is
released, so the hook may take the window locks below, which nest `g_xfer_lock`.

`g_user_mutex_lock` is held across the read and the write of the mutex state
(`mm_user_read`, `mm_user_write`) and so nests `g_contexts_lock`,
`regions_lock`, `g_paging_lock` and `g_pfa_lock`. The user-memory accessor
pins a frame under `regions_lock` → `g_paging_lock` → `g_pfa_lock`
(`paging_pin_user_page_in_root`) and calls its callback with none of them held.

### Runtime group

```
g_arena_lock
  └─ g_overlay_lock
       ├─ g_linmem_slot_lock
       ├─ g_member_alias_lock
       │    └─ g_pid_config_lock
       ├─ g_paging_lock
       └─ g_xfer_lock

Ring3LinmemMapState.lock
  └─ g_mmap_lock

g_pid_maps_lock / g_warp_small_lock
  └─ g_pfa_lock
```

- The accept callback of `linmem_arena_find` runs under `g_arena_lock` and may
  take only `g_overlay_lock`.
- Page tables are changed under `g_member_alias_lock`, never under
  `g_pid_config_lock`.
- `Ring3LinmemMapState.lock` is never taken while `g_ring3_linmem_lock` is held.

### Service locks

`g_cap_lock`, `g_subsystem_lock`, `g_pm_apps_lock`, and `g_nd_borrow_lock` nest
the allocator locks (`g_slab_lock`, `g_pfa_lock`). `g_cap_lock` is released before
`device_window_release`, so it does not nest `g_window_lock`.

### Leaf locks

`g_gicd_lock` takes no other lock. It is acquired while holding `g_spi_lock`, or
`g_msi_lock` on a GICv2m.

`g_serial_lock` takes no other lock. It may be taken while holding any lock
except `g_pfa_lock`.

A lock in the inventory with no order listed here has no recorded nesting. A
change that nests one adds the order to this section.

---

## Cross-group rules

- No lock from the **memory group** is acquired while holding a lock from the
  **scheduler / IPC group**, and the reverse holds too, with one exception:
  **allocation**. Tables and queues grow on demand (no fixed-size tables), so
  `g_endpoint_table_lock`, `g_select_table_lock`, `ep->lock`,
  `g_process_table_lock` and `g_thread_table_lock` may be held across growth,
  which takes `g_slab_lock` and `g_pfa_lock`. The direction is one-way: a holder
  of `g_slab_lock` or `g_pfa_lock` takes no scheduler or IPC lock, so the
  exception cannot close a cycle.
- `__atomic_*` and `__sync_*` operations on individual flags
  (`blocking_transition`, etc.) are not spinlocks and carry no ordering constraint relative to the above
  hierarchy — they use explicit memory-order arguments instead.

---

## Checklist for new lock sites

Before adding a `spinlock_lock` call, answer:

1. **Which locks (if any) are already held** at every call site?
2. **Is the new acquisition consistent** with the hierarchy above?
   - Is every lock already held to the left of the new one in the trees above?
   - `g_pfa_lock`: does the critical section take no other lock and write no log?
   - Leaf locks: confirm the new lock does not call out to any other spinlock
     internally.
3. **Are there reverse paths?**  Search for any code that holds the *new* lock
   and calls into code that acquires any lock you hold at the call site.
4. **Add a comment** at the acquisition site citing the lock order, e.g.:
   ```c
   /* Lock order: g_thread_table_lock → cs->lock */
   ksync_spinlock_lock(&cs->lock);
   ```

---

## Known exceptions and notes

- `g_thread_table_lock` and `g_contexts_lock` are not leaf locks. Each nests
  the locks its tree above records (the ready-queue lock; the region, paging,
  slab and frame-allocator locks), and those nestings are acyclic. No leaf rule applies
  to them.

- `g_endpoint_table_lock → ep->lock`: the table lock is held while acquiring
  the endpoint lock to prevent the slot being freed between lookup and lock.
  The table lock is released immediately after `ep->lock` is acquired.  All
  subsequent work is done under `ep->lock` alone.
- A notification endpoint's grant list (`grants`, `grant_count`) is read and
  changed under its `ep->lock` only; growing it allocates under that lock.
  `ipc_notify_grant` re-checks its grantee endpoint after dropping `ep->lock`,
  never while holding it, so two endpoint locks are never held. The release
  sweep (`ipc_endpoints_drop_dead_peers_locked`) takes each surviving
  endpoint's lock in turn under `g_endpoint_table_lock`.
- A message endpoint's borrow-offer counts (`offers`, one entry per lender) are
  read and changed under its `ep->lock` only; the first offer of a lender
  allocates its entry under that lock. `ipc_offer_reserve` takes the count,
  releases `ep->lock`, and only then allocates the notice and takes
  `g_endpoint_table_lock` for the lender's context watch
  (`ipc_context_watch_once`), so the two are never nested in that order.
- A borrow offer (`xfer_buffer_borrow_offer`, `xfer_buffer/xfer_buffer_offer.c`)
  runs the IPC reservation, the registry borrow under `g_xfer_lock` and the IPC
  post as three steps with no lock held across them. No IPC lock is taken under
  `g_xfer_lock` and `g_xfer_lock` is not taken under an IPC lock: the two groups
  have no edge.

- SMP interrupt safety: `ksync_spinlock_lock` (and `spinlock_lock` below it) saves
  and masks interrupts on the local CPU and disables preemption, so no interrupt
  handler runs on a CPU that holds a spinlock. `ksync_spinlock_lock_noirq` and
  `spinlock_try_lock` leave interrupts alone and pair with the `_noirq` unlock; a
  lock taken that way must not be taken by an interrupt handler.
  The `cli` in `kernel_boot_run_scheduler_loop` is separate and only prevents
  re-entrant scheduler invocation from the timer ISR on the local CPU — it
  does not substitute for spinlocks on shared state.
