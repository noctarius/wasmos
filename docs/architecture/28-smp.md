# 28 — Symmetric Multi-Processing (SMP)

## Status

> **Documentation status: Implemented reference.** The bring-up, per-CPU state,
> scheduling, and TLB contracts ship on both architectures; CPU hotplug and NUMA
> awareness are out of scope.

Implemented on x86_64 (Phases 0–9) and on aarch64, where secondaries start
through PSCI `CPU_ON` ([38-aarch64-platform.md](38-aarch64-platform.md), *SMP*).
`WASMOS_SMP=0` is the default; on x86_64 enabling it requires
`WASMOS_IRQ_IOAPIC=1`. The rest of this document describes the x86_64
bring-up; the per-CPU, scheduler and memory-ordering contracts are shared.

---

## Overview

WASMOS follows the Linux model for SMP bring-up: the kernel boots single-core
(BSP only), completes all single-core initialisation, then switches into
multi-core mode by waking Application Processors (APs) one at a time via the
INIT-SIPI-SIPI protocol. APs join the scheduler after the BSP's full init
sequence is complete.

SMP requires I/O APIC mode (`WASMOS_IRQ_IOAPIC`) and is controlled by a
separate build-time Kconfig option:

```
config WASMOS_SMP
    bool "Enable Symmetric Multi-Processing (SMP)"
    depends on WASMOS_IRQ_IOAPIC || WASMOS_ARCH_AARCH64
    default n
```

When `WASMOS_SMP = 0` (the default), the kernel compiles and runs identically
to the pre-SMP baseline. The per-CPU data structure (`cpu_local_t`) exists in
both configurations; `cpu_local()` returns `&g_cpus[0]` unconditionally when
SMP is disabled.

---

## Steady-State AP Contract

After bring-up each online AP runs the identical scheduler loop as the BSP:

```c
kernel_boot_run_scheduler_loop();   /* for (;;) { arch_irq_disable(); process_schedule_once(); ... } */
```

The contract for what an AP may do in steady state:

- **Kernel and ring3 scheduling.** APs use per-CPU ready queues with IRQ-safe
  synchronization and work stealing. Any CPU may dispatch a kernel thread
  (ring0) or user thread (ring3). The context-switch path loads the correct CR3
  on each dispatch, so ring3 contexts execute normally on any CPU.
- **Shared address space.** All CPUs share the same higher-half kernel PML4.
  A mapping that is removed or changed while another CPU may hold it is
  invalidated everywhere with `paging_invalidate_range_all` — see
  [MM/TLB Safety Contract](#mmtlb-safety-contract).
- **Per-CPU isolation.** `current_process`, `current_thread`, `sched_ctx`,
  `preempt_disable_count`, `pm_preempt_safe_depth`, and `in_scheduler` live in
  `cpu_local_t`. Each AP has
  its own copy; there is no cross-CPU scheduler state sharing outside the
  spinlock-protected ready queue.
- **Serialized global state.** The remaining intentionally global allocators
  and registries (page-frame allocator, process/thread slot tables, MM
  context registry) are serialized with IRQ-safe spinlocks,
  and the early list fallback arena uses an atomic bump offset during
  bootstrap.
- **No AP-exclusive device work.** APs do not own interrupts, perform MMIO init,
  or interact with the IOAPIC RTE table. Device IRQs remain BSP-delivered (see
  [Interrupt Affinity and Timer Delivery](#interrupt-affinity-and-timer-delivery)).
- **Per-CPU LAPIC timer.** Each AP runs its own periodic timer for quantum
  accounting. Timer ticks decrement the current thread's `ticks_remaining` on the
  CPU that is running that thread.

This is a **full multi-core kernel + ring3 scheduling model** with per-CPU run
queues and work stealing.

---

## Kconfig / build wiring

`WASMOS_SMP` is a Kconfig bool (`Kconfig`) that depends on `WASMOS_IRQ_IOAPIC`
on x86_64 and is always available on aarch64; kconfiglib enforces the
dependency when it resolves a build directory's `.config`. The two
`configs/{x86_64,aarch64}_warp_smp_defconfig` files select it.

The `kernel` toolchain profile (`scripts/buildgen/toolchains.py`) passes it to
every kernel object as `-DWASMOS_SMP=<0|1>` alongside the other `WASMOS_*`
defines. For an SMP kernel, `scripts/system/BUILD.py` starts QEMU with
`-smp <WASMOS_QEMU_SMP_CPUS>` (Kconfig, 2 to 16, default 4) and exports the count
to the test harness as `WASMOS_QEMU_SMP_COUNT`.

---

## Per-CPU data structure

### `cpu_local_t`  (`src/kernel/include/cpu_local.h`)

`cpu_local_t` is arch-neutral. Architecture-private per-CPU state lives in an
embedded `arch_cpu_t arch` member, defined by the target's
`include/arch/<arch>/cpu_local_arch.h` and selected through
`include/arch/cpu_local_arch.h`. Only code under `arch/` touches `arch`.

```c
#define WASMOS_MAX_CPUS  16

typedef struct cpu_local {
    struct cpu_local    *self;              /* offset 0: per-CPU register target */
    uint32_t             cpu_id;            /* logical index 0..N-1 */
    volatile uint8_t     started;           /* AP writes 1 when fully online */
    volatile uint8_t     in_context_switch; /* offset asserted for context_switch.S */
    arch_cpu_t           arch;              /* architecture-private, see below */

    /* Abridged from here on: the fields the text below refers to, in order. */
    process_t         *current_process;
    thread_t          *current_thread;
    /* preempt_disable_count, pm_preempt_safe_depth, in_scheduler,
     * irq_disable_depth, irq_handler_depth, kernel_teardown_depth,
     * irq_saved_flags */
    cpu_sched_t        sched;
    /* steal_count, dispatch_count, last_dispatched_pid */
    process_context_t  sched_ctx;
    /* need_resched, current_pid, resched watchdog, last_index,
     * last_run_result, heap binding, idle_thread, abort-loop report */
} cpu_local_t;

/* x86_64: include/arch/x86_64/cpu_local_arch.h */
typedef struct {
    uint32_t apic_id;               /* hardware LAPIC ID from MADT */
    uint64_t gdt[GDT_ENTRY_COUNT];
    tss_t    tss;                   /* rsp0 / ist1 point at per-CPU stacks */
} arch_cpu_t;

extern cpu_local_t  g_cpus[WASMOS_MAX_CPUS];
extern uint32_t     g_cpu_count;   /* CPUs discovered in MADT, minimum 1 */
```

`in_context_switch` is asserted to be at offset 13.
`tss_t` and `GDT_ENTRY_COUNT` live in `cpu_x86_64.h`. The SMP bring-up entry
points (`smp_init`, `smp_cpus_up`, `smp_ap_c_entry`) are declared in the
neutral `include/smp.h` and implemented in `arch/x86_64/smp.c`.

### `cpu_local()` accessor

```c
#if WASMOS_SMP
static inline cpu_local_t *cpu_local(void) {
    return arch_cpu_local_self();   /* x86_64: mov %gs:0 */
}
#else
static inline cpu_local_t *cpu_local(void) { return &g_cpus[0]; }
#endif
```

GS base is written via MSR `0xC0000101` (`IA32_GS_BASE`) at the end of
`cpu_init()` for the BSP and at the start of `smp_ap_c_entry()` for each
AP. The self-pointer at `cpu_local_t.self` (offset 0) is set to
`&g_cpus[cpu_id]` before GS is loaded, so `mov %%gs:0` immediately returns the
correct pointer.

The IDT is a single shared global loaded by all CPUs (`lidt` in both
`cpu_init()` and `smp_ap_c_entry()`). Each CPU has its own GDT and TSS.

---

## Boot sequence

```
kmain()
  ├─ cpu_init()             ← fills g_cpus[0] (BSP): GDT, TSS, GS base
  ├─ mm_init(), ipc_init(), process_init(), ...
  ├─ the idle and init processes are spawned
  ├─ timer_init()           ← lapic_init()
  ├─ irq_late_init()        ← ioapic_init(): MADT scan (SMP: appends APs to g_cpus[])
  ├─ smp_init()             ← records the BSP's APIC id, no-op when SMP=0
  ├─ arch_irq_enable()
  ├─ smp_cpus_up()          ← sends INIT-SIPI-SIPI per AP, no-op when SMP=0
  └─ kernel_boot_run_scheduler_loop()
```

`smp_init()` runs immediately after the interrupt controllers are live. It
records `g_cpus[0].arch.apic_id`, makes the BSP a TLB shootdown target, and logs
the CPU count. It does not wake any APs.

`smp_cpus_up()` runs after the scheduler is initialized so that APs can enter the
run loop as soon as they complete their per-CPU setup.

---

## MADT type-0 CPU discovery

`madt_parse()` in `ioapic.c` walks the MADT for type-1 (I/O APIC) and type-2 (IRQ
override) entries, and under `WASMOS_SMP` for type-0 (processor) entries:

```c
typedef struct {
    acpi_madt_entry_t hdr;
    uint8_t           processor_uid;
    uint8_t           apic_id;
    uint32_t          flags;        /* bit 0: enabled */
} __attribute__((packed)) acpi_madt_processor_t;
```

For each enabled type-0 entry up to `WASMOS_MAX_CPUS`, `madt_parse()` records
the APIC ID in `g_cpus[g_cpu_count]` and increments `g_cpu_count`. The BSP
entry (APIC ID matching `lapic_read_id()`) is skipped, because `cpu_init()`
filled `g_cpus[0]`; APs fill `g_cpus[1..N-1]`.

When `WASMOS_SMP = 0` the type-0 branch is compiled out and `g_cpu_count`
stays 1.

---

## Interrupt Affinity and Timer Delivery

IRQ routing in IOAPIC mode (the only mode that supports SMP) is BSP-centric.
The table below gives the complete picture:

| Source                        | Delivered to       | Notes                                                                                                                                                                                                                                            |
|-------------------------------|--------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Device IRQs (IOAPIC RTE 1–15) | BSP (LAPIC 0) only | All 16 RTEs are programmed with physical destination LAPIC 0. Reprogramming RTE destination for per-CPU affinity is not implemented.                                                                                                      |
| Scheduler timer ticks         | Every online CPU   | Each AP calls `lapic_ap_enable()` in `smp_ap_c_entry()`. Every CPU receives its own periodic LAPIC timer interrupt and runs `timer_handle_irq()` / `process_tick()` independently against its own `cpu_local()`.                                |
| IRQ0 / vector 32 (timer)      | Every online CPU   | In IOAPIC mode the LAPIC timer replaces the PIT. The IOAPIC RTE for IRQ0 stays masked; every CPU, the BSP included, takes vector 32 from its *own* LAPIC timer and reaches `x86_timer_irq_handler`. |
| INIT/SIPI IPIs                | APs (targeted)     | Used only during bring-up.                                                                                                                                                                                                                       |
| NMI                           | Every CPU, or one  | kpanic's stop (all but self), the TLB shootdown signal (targeted, per online CPU), and a diagnosis request's fan-out (targeted, per asked CPU; doc 25, "Diagnosis Requests and the Per-CPU Block"). See [MM/TLB Safety Contract](#mmtlb-safety-contract). No remote-wakeup IPI exists. |
| aarch64 SGI 1 / SGI 2         | Every other CPU    | kpanic's stop (`GIC_SGI_STOP`) and a diagnosis request's fan-out (`GIC_SGI_DIAG`); Group 0 FIQs where the kernel owns the GIC's groups (doc 38). |

`docs/architecture/05-x86-cpu-architecture.md` describes IOAPIC RTE programming
in detail, including how all RTEs default to fixed delivery to LAPIC 0.

---

## LAPIC ICR helpers

Functions in `lapic.c` guarded by `#if WASMOS_SMP`:

```c
uint32_t lapic_read_id(void);
void     lapic_send_init_ipi(uint32_t apic_id);
void     lapic_send_sipi(uint32_t apic_id, uint8_t vector);
void     lapic_send_nmi(uint32_t apic_id);      /* TLB shootdown */
void     lapic_send_nmi_reentrant(uint32_t apic_id); /* diagnosis fan-out, from NMI context */
void     lapic_send_nmi_allbutself(void);       /* kpanic stop */
void     lapic_ap_enable(uint32_t hz);          /* AP LAPIC and timer */
```

`lapic_send_*` writes the destination APIC ID into ICR_HI (`LAPIC_REG + 0x310`)
then the command word into ICR_LO (`LAPIC_REG + 0x300`). Each send busy-waits
on the delivery-status bit (ICR_LO bit 12) before returning. The INIT helper then
delays about 10 ms and the SIPI helper about 200 µs.

---

## AP trampoline  (`src/kernel/arch/x86_64/smp_trampoline.S`)

APs reset into 16-bit real mode. The trampoline is a small blob placed at
physical address `0x1000` (vector `0x01` for SIPI). It transitions through
16-bit → 32-bit protected → 64-bit long mode before calling into C.

### Data slots (written by BSP before SIPI)

| Physical address | Size     | Content                                 |
|------------------|----------|-----------------------------------------|
| `0x500`          | 8 bytes  | CR3 — kernel PML4 physical address      |
| `0x508`          | 8 bytes  | 64-bit C entry point (`smp_ap_c_entry`) |
| `0x510`          | 8 bytes  | Initial RSP (top of AP kernel stack)    |
| `0x518`          | 6 bytes  | GDT pseudo-descriptor (limit + base)    |
| `0x51E`          | 4 bytes  | `cpu_id`, passed to the C entry in EDI  |

The trampoline is linked into the kernel image as `.text.smp_trampoline`, and
`smp_trampoline_setup()` copies it to `0x1000` and fills the slots for each AP. Two
separate 4 KiB PTEs cover the two low pages with distinct permissions:

- `0x1000` — trampoline code page: `MEM_REGION_FLAG_READ | WRITE | EXEC`.
  APs fetch and execute from this page during the 16→64-bit transition.
- `0x0000` — data slot page (holds the `0x500`–`0x518` slot block): `MEM_REGION_FLAG_READ | WRITE`, NX.
  Keeping this page non-executable means AP bring-up does not open execute
  permission on the zero-page.

The `0x1000` page is also reserved from the general page-frame allocator during
`pfa_init()` so no allocation can be placed on the trampoline page.

### Transition outline

```
[16-bit real mode @ 0x1000]
  load GDT from [0x518]
  set CR0.PE=1
  far jump → [32-bit PM stub]

[32-bit PM stub]
  load CR3 from [0x500]
  enable PAE (CR4.PAE), set EFER.LME and EFER.NXE
  set CR0.PG=1
  far jump → [64-bit stub]

[64-bit stub]
  load RSP from [0x510], EDI from [0x51E]
  call *[0x508]              ; → smp_ap_c_entry(cpu_id)
```

---

## AP C entry  (`smp_ap_c_entry` in `smp.c`)

```c
void smp_ap_c_entry(uint32_t cpu_id)
{
    cpu_local_t *cpu = &g_cpus[cpu_id];

    /* Private GDT and TSS, shared IDT, GS base. */
    x86_ap_cpu_init(cpu_id);

    /* The NMI vector is live: this CPU can take a TLB shootdown. */
    tlb_shootdown_cpu_online(cpu_id);

    /* Scheduler state and idle thread exist before the timer can tick. */
    process_ap_init();
    process_spawn_idle_ap(cpu_id);

    lapic_ap_enable(250u);

    /* Signal the BSP that this AP is live. */
    __atomic_store_n(&cpu->started, 1, __ATOMIC_RELEASE);

    /* Join the scheduler; never returns. */
    kernel_boot_run_scheduler_loop();
}
```

The listing is abridged: error reporting is left out.

---

## BSP wake-up sequence  (`smp_cpus_up` in `smp.c`)

For each AP `i` in `1..g_cpu_count-1`:

1. Take the AP's IST1 and RSP0 stacks from the static arrays `g_ap_ist_stacks`
   and `g_ap_rsp0_stacks` (16 KiB each) and fill its GDT and TSS
   (`x86_cpu_prepare_ap`).
2. Write AP stack, CR3, entry point, GDT and `cpu_id` into data slots at `0x500`,
   and copy the trampoline code (`smp_trampoline_setup`).
3. `lapic_send_init_ipi(g_cpus[i].arch.apic_id)`, which delays ~10 ms.
4. `lapic_send_sipi(g_cpus[i].arch.apic_id, 0x01)`, which delays ~200 µs.
5. Second `lapic_send_sipi` (Intel spec requires two SIPIs).
6. Spin on `g_cpus[i].started`, bounded by 50,000,000 `pause` iterations. The
   bound is a count, not a duration.

**On success:** the AP is live. `g_cpus[i].started == 1` and the AP is already
in the scheduler loop.

**On timeout (degraded mode):** the BSP logs a warning and continues. The
system is still valid:
- `g_cpu_count` is not decremented; it reflects MADT-discovered CPUs.
- The timed-out AP's `started` flag remains `0`; it never entered the
  scheduler loop, so no threads are dispatched to it.
- No retry is attempted. The AP is permanently absent for this boot.
- All threads remain schedulable on whichever CPUs did come online.
- If every AP times out the kernel continues single-core on the BSP only,
  identical to an `WASMOS_SMP=0` build except that the per-CPU spinlock
  overhead is still present.

---

## Scheduler changes

### Globals migrated to `cpu_local_t`

Historical mapping from the single-core scheduler:

| Former global (process.c)       | New location                         |
|---------------------------------|--------------------------------------|
| `g_current_process`             | `cpu_local()->current_process`       |
| `g_current_thread`              | `cpu_local()->current_thread`        |
| `process_context_t g_sched_ctx` | `cpu_local()->sched_ctx`             |
| `g_preempt_disable_count`       | `cpu_local()->preempt_disable_count` |
| `g_in_scheduler`                | `cpu_local()->in_scheduler`          |

`preempt_disable()`, `preempt_enable()`, and `preempt_disable_depth()` are
thin wrappers around `cpu_local()->preempt_disable_count`.

### Ready queue

Each CPU has its own run queue, `cpu_local()->sched` (`cpu_sched_t`,
`src/kernel/include/sched.h`), guarded by its own spinlock: one FIFO per priority
(`SCHED_PRIO_MAX` = 7) and a bitmap of the non-empty ones. `cpu_sched_enqueue()`
links a READY thread, and `cpu_sched_pick_next()` takes the highest-priority one or
the CPU's idle thread.

A CPU whose own queue is empty steals: `cpu_sched_try_steal()` try-locks the other
CPUs' queues and takes the highest-priority thread that is not an idle thread, is
not marked `sched_sticky`, and may run on the stealing CPU under its affinity.
[29-threadable-scheduler.md](29-threadable-scheduler.md) describes placement and
wakeup.

### Ready-gated spawn for service/driver children

Under SMP, an AP can pick up a newly enqueued process before process-manager
has finished setting `require_explicit_ready = 1`. If the child blocks on IPC
before PM arms the sync-ready wait, it auto-marks itself ready and the
`start` call returns prematurely while the service is still initialising.

`process_spawn_as_ready_gated_parked()` prevents this: it spawns the process
BLOCKED and sets the explicit-ready requirement, so no CPU can run it. The process
manager finishes the child's setup and then calls `process_unpark_pid()`, which
makes it runnable. This helper is used for the children that signal readiness with
`notify_ready` (`process_manager_spawn.c`); others are spawned parked without the
gate.

---

## Spinlocks

`spinlock_t` is one word (`volatile uint32_t state`). `spinlock_lock()` saves and
disables interrupts, disables preemption, and tries an atomic exchange on the word.
On failure it undoes all three, calls `arch_cpu_relax()` (`pause` on x86_64), and
starts over, so a waiting CPU keeps taking interrupts. `spinlock_unlock()` releases
the word, re-enables preemption, and restores the interrupt state.

`spinlock_try_lock()` and the `_noirq` variants touch only the word: the caller owns
the interrupt and preemption state, and a lock taken with `try_lock` is released
with `spinlock_unlock_noirq()`. Kernel code uses the `ksync_spinlock_*` wrappers
from `include/sync/spinlock.h`.

---

## Memory barriers

Accesses to `cpu_local()->started` use `__ATOMIC_RELEASE` (store) and
`__ATOMIC_ACQUIRE` (load) to ensure the AP's initialisation stores are visible
to the BSP before `started` is read as 1. All other inter-CPU state (ready
queue, process table) is protected by spinlocks, which imply full barriers on
acquire and release.

---

## MM/TLB Safety Contract

`paging_invalidate_range_all(va, len)` (`paging.h`) is the one call for a
mapping that is removed or changed while another CPU may have used it. It
returns once no CPU can use a translation of the range cached before the call.
Adding a mapping where none was present needs only the local
`paging_invalidate`: no CPU caches an absent translation.

- **x86_64.** INVLPG acts on one CPU, so the call runs the request and
  acknowledgement protocol in `tlb_shootdown.c`: the sender takes the request
  lock, invalidates locally, publishes the range, marks every other online
  CPU pending and NMIs each one; a target invalidates in its NMI handler and
  only then clears its mark, and the sender returns when every mark is clear.
  The signal is the NMI because a target may be spinning with interrupts
  masked on a lock the sender holds; an ordinary vector would deadlock there.
  A CPU waiting for a spinlock also answers its pending request on each
  failed attempt (`arch_spin_masked_poll` → `tlb_shootdown_poll`), so that
  wait completes even when the NMI is held back: QEMU TCG on an arm64 host
  keeps a CPU NMI-blocked past its handler's `iretq` (#796). A mark holds the
  request's sequence number and a target clears it only while it still holds
  the number it read, so an answer interrupted by the NMI handler, which
  answers the same request, cannot acknowledge the next one.
  Because the poll answers a request without its NMI, that NMI can arrive
  after the request is done, or after the next one was marked. The handler
  (`tlb_shootdown_service`) counts signals sent against signals taken, and
  the ones a catch-up counted before they arrived (`g_signals_ahead`) claim the
  late NMIs as shootdown signals; unclaimed, each reaches the unexpected-NMI
  path and its diagnosis dump. Late NMIs show under KVM, not under TCG on an
  arm64 host, so a change to NMI or shootdown code is validated with the x86
  batteries on a KVM host. A counted-ahead signal never expires, so one that
  was merged into an earlier delivery swallows a later foreign NMI
  (TODO(#969), `tlb_shootdown.c`).
  A CPU becomes a target (`tlb_shootdown_cpu_online`) once its NMI vector is
  live, before it runs anything that could cache a changing translation.
  During a panic the sender stops waiting.
- **aarch64.** `TLBI ...IS` is broadcast in hardware and the `DSB ISH` after
  it completes only once every CPU has dropped the entries, so the call needs
  no request ([38-aarch64-platform.md](38-aarch64-platform.md)).

Callers: `linmem_slot_decommit` invalidates a slot's pages everywhere before it
frees their frames, `device_window_release` invalidates a window before its
VA span is reused, and `paging.c` itself makes the call when
`paging_map_4k_in_root` replaces a present entry and in
`paging_unmap_4k_in_root` and `paging_unmap_range_in_root`. `debug.tlb_shootdown_test=1` checks the contract from every
CPU (`tests/test_tlb_shootdown.py`).

Address-space teardown (`process_reap`) still relies on the reaped process
being a zombie no CPU runs; a root is never torn down under a running CPU.

---

## What is out of scope for this phase

- CPU hotplug / ACPI re-enumeration.
- NUMA awareness.

---

## Validation

### Required build configuration

```
WASMOS_SMP=1        (depends on WASMOS_IRQ_IOAPIC=1, the default IRQ mode)
```

QEMU must expose at least 2 vCPUs:

```
qemu-system-x86_64 ... -smp 2
```

### Expected boot evidence (serial log)

| Log fragment                            | Meaning                                                                                                   |
|-----------------------------------------|-----------------------------------------------------------------------------------------------------------|
| `[smp] bringing up N APs`               | SMP bring-up path entered                                                                                 |
| `[smp] ap 1 online`                     | AP 1 came online successfully                                                                             |
| `[test] sched progress ok`              | The CPUs together made `SCHED_PROGRESS_MARKER_SWITCHES` dispatches; it does not show which CPU made them  |
| `[test] preempt ok`                     | Timer preemption fired on at least one CPU                                                                |
| No `[smp] ap N TIMEOUT` line            | All MADT-discovered APs came online within the bounded wait                                               |

### Regression targets

| Target                                                              | What it proves                                                         |
|---------------------------------------------------------------------|------------------------------------------------------------------------|
| `ninja -C out/<dir> run-qemu-test` with a `*_single_defconfig` tree | The `WASMOS_SMP=0` baseline is not regressed by the SMP infrastructure |
| `ninja -C out/<dir> run-qemu-test` with a `*_smp_defconfig` tree    | APs come online, scheduler dispatches across CPUs (`-smp 4`)           |

`configs/wasmos_defconfig` leaves `WASMOS_SMP` off, so a tree seeded from it
does not exercise the AP bring-up path. CI's `defconfig` job
(`.github/workflows/ci.yml`) builds and boots every configuration -- the four
`{x86_64,aarch64}_warp_{single,smp}`,
each on its own architecture's runner -- and runs the SMP scheduler stress test
(`run-qemu-sched-stress-test`) on the `_smp` ones.

---

## Files changed / created

Historical record of the change that added SMP. Later changes moved or replaced some
of this; the sections above describe the current code.

| File                                          | Change                                                                                           |
|-----------------------------------------------|--------------------------------------------------------------------------------------------------|
| `Kconfig`                                     | Add `WASMOS_SMP` option (depends on `WASMOS_IRQ_IOAPIC`)                                         |
| `scripts/buildgen/toolchains.py`              | Pass `-DWASMOS_SMP=0`/`1` in the `kernel` profile flags                                          |
| `src/kernel/include/arch/x86_64/cpu_x86_64.h` | Expose `tss_t`, `GDT_ENTRY_COUNT`, stack size constants                                          |
| `src/kernel/include/cpu_local.h`              | New — `cpu_local_t`, `g_cpus[]`, `cpu_local()` accessor                                          |
| `src/kernel/arch/x86_64/smp.c`                | New — `g_cpus[]` definition, `smp_init()`, `smp_cpus_up()`, `smp_ap_c_entry()`, trampoline setup |
| `src/kernel/arch/x86_64/smp_trampoline.S`     | New — 16→32→64-bit AP boot stub                                                                  |
| `src/kernel/arch/x86_64/cpu_x86_64.c`         | Migrate to `g_cpus[0]`; GS base MSR setup; remove static GDT/TSS/stacks                          |
| `src/kernel/arch/x86_64/ioapic.c`             | Add MADT type-0 CPU discovery (`#if WASMOS_SMP`)                                                 |
| `src/kernel/arch/x86_64/lapic.c`              | Add ICR helpers: `lapic_read_id`, `lapic_send_init_ipi`, `lapic_send_sipi`                       |
| `src/kernel/include/arch/x86_64/lapic.h`      | Declare new ICR helpers                                                                          |
| `src/kernel/process.c`                        | Replace scheduler globals with `cpu_local()` accessors; add ready-queue spinlock                 |
| `src/kernel/include/process.h`                | Update `preempt_disable_*` to use `cpu_local()`                                                  |
