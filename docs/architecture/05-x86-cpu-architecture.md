## x86_64 CPU Architecture

> **Documentation status: Implemented reference.** The CPU setup, the three
> interrupt-controller modes, MSI delivery, and exception handling described here
> ship.

This document describes the low-level x86_64 CPU setup: the GDT, IDT, and TSS
structures; the interrupt controller and IRQ routing model; exception handling
and page fault classification; and the syscall gate.

The code lives in `src/kernel/arch/x86_64/`. IRQ line sharing
(`src/kernel/irq_sharing.c`), the MSI vector table (`src/kernel/msi_vectors.c`),
and the MMIO write helper (`src/kernel/mmio.c`) are architecture-neutral.

---

### Descriptor Tables

**Source**: `cpu_x86_64.c`

#### GDT

```c
#define GDT_ENTRY_COUNT 7

#define KERNEL_CS_SELECTOR  0x08
#define KERNEL_DS_SELECTOR  0x10
#define USER_CS_SELECTOR    0x18
#define USER_DS_SELECTOR    0x20
#define KERNEL_TSS_SELECTOR 0x28  /* two slots: TSS low + TSS high */
```

The GDT has 7 entries (indices 0–6). Each CPU owns a copy (`cpu->arch.gdt`) made
from `k_gdt_template`, with its own TSS descriptor:

| Index | Selector | Value                | Meaning                                       |
|-------|----------|----------------------|-----------------------------------------------|
| 0     | —        | `0x0000000000000000` | Null                                          |
| 1     | `0x08`   | `0x00AF9A000000FFFF` | Kernel CS — long mode, DPL 0, non-conforming  |
| 2     | `0x10`   | `0x00AF92000000FFFF` | Kernel DS — writable data, DPL 0              |
| 3     | `0x18`   | `0x00AFFA000000FFFF` | User CS — long mode, DPL 3                    |
| 4     | `0x20`   | `0x00AFF2000000FFFF` | User DS — writable data, DPL 3                |
| 5     | `0x28`   | Computed             | TSS low (64-bit system descriptor, type 0x89) |
| 6     | —        | Computed             | TSS high (upper 32 bits of TSS base); second half of the `0x28` descriptor, never a selector |

`gdt_install()` loads GDTR, performs a far-return (`lretq`) to reload CS to
`0x08`, reloads DS/ES/SS to `0x10`, then loads the TSS selector via `ltr`.
FS and GS are not reloaded, because GS base holds the per-CPU pointer.

#### TSS

```c
typedef struct __attribute__((packed)) {
    uint32_t reserved0;
    uint64_t rsp0;       // kernel stack for ring0 entry from ring3
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist1;       // dedicated stack for IRQ0 (timer)
    uint64_t ist2–ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iopb;       // set to sizeof(tss_t) — no I/O permission bitmap
} tss_t;
```

Constants:
- `IRQ0_IST_INDEX = 1` — timer uses IST slot 1
- `CPU_IST_STACK_SIZE = 16384` — 16 KiB for IST1 and rsp0 stacks
- `g_irq0_ist_canary = 0xCAFEBABEDEADC0DE` — stack overflow sentinel written to the base of the BSP's IST1 stack

`tss_init()` fills `g_irq0_ist_stack` with `0xCC` bytes, writes the canary at
the base, then sets `rsp0` and `ist1` of the BSP's TSS (`cpu->arch.tss`) to the
top of their respective stacks. An AP's TSS is filled by `x86_cpu_prepare_ap()`;
AP stacks carry no canary. `iopb` is set to `sizeof(tss_t)` to deny I/O permission
bitmap access to user mode.

`cpu_set_kernel_stack(rsp0)` updates the calling CPU's `arch.tss.rsp0` at
context-switch time to point to the thread's kernel stack. A zero argument is
ignored.

#### IDT

```c
#define IDT_ENTRY_COUNT 256
#define EXCEPTION_COUNT 32

#define IDT_TYPE_INTERRUPT_GATE      0x8E  // DPL 0, present
#define IDT_TYPE_INTERRUPT_GATE_USER 0xEE  // DPL 3, present (syscall gate)
```

`idt_install()` zeros all 256 entries, then installs:
- Vectors 0–31: exception stubs from `x86_exception_stub_table[]` using
  `IDT_TYPE_INTERRUPT_GATE` (DPL 0, kernel-only). Vector 2 uses `isr_nmi`
  (*NMI*, below).
- Vectors 32–47 (`IRQ_VECTOR_BASE` to `IRQ_VECTOR_BASE + IRQ_COUNT - 1`):
  IRQ stubs from `x86_irq_stub_table[]` using `IDT_TYPE_INTERRUPT_GATE`.
  Vector 32 (IRQ0, timer) uses `idt_set_gate_ist(..., IRQ0_IST_INDEX)` to
  run on the dedicated IST1 stack.
- Vectors 48–63 (MSI) and 255 (LAPIC spurious), in the two LAPIC modes only.
- Vector `0x80` (128): `isr_syscall_128` with `IDT_TYPE_INTERRUPT_GATE_USER`
  (DPL 3, callable from ring 3 via `int 0x80`).

#### Higher-Half Relocation

`cpu_relocate_tables_high()` is called after the kernel switches to its own
root, which maps the kernel image at the higher half. It adjusts all physical pointers in the GDT (TSS base),
TSS (rsp0, ist1), the per-CPU self pointer, and `IA32_GS_BASE`, and reloads
GDTR/IDTR/TR with the high-alias addresses.

---

### Interrupt Controller and IRQ Routing

**Source**: `arch/x86_64/irq_x86_64.c`, `arch/x86_64/lapic.c`,
`arch/x86_64/ioapic.c`

The interrupt controller is selected at build time via the `WASMOS_IRQ_MODE`
compile-time define, configured through the Kconfig `choice`
`WASMOS_IRQ_PIC / WASMOS_IRQ_LAPIC / WASMOS_IRQ_IOAPIC`:

| Mode                | `WASMOS_IRQ_MODE` | Controller                 | Timer source         | Ext. device IRQs |
|---------------------|-------------------|----------------------------|----------------------|------------------|
| `WASMOS_IRQ_PIC`    | 0                 | Legacy 8259 PIC + PIT ch.0 | PIT channel 0        | via 8259         |
| `WASMOS_IRQ_LAPIC`  | 1                 | LAPIC + 8259 virtual wire  | LAPIC periodic timer | via 8259 (LINT0) |
| `WASMOS_IRQ_IOAPIC` | 2                 | LAPIC + I/O APIC           | LAPIC periodic timer | via IOAPIC       |

All three modes share the same IDT vectors (32–47 for IRQs, 0x80 for syscall)
and the same IPC-based IRQ routing table. The default is `WASMOS_IRQ_IOAPIC`.

In LAPIC mode the 8259 stays active and delivers device IRQs 1–15 to the CPU
through the LAPIC's LINT0 pin, configured as ExtINT; only IRQ 0 moves to the
LAPIC timer. Both modes that use the 8259 keep its mask bytes unlocked, so SMP
requires IOAPIC mode.

```c
#define IRQ_VECTOR_BASE 32
#define IRQ_COUNT       16
```

An interrupt reaches its driver as `WASMOS_IPC_IRQ_EVENT_TYPE` (0xFF00,
`abi/opcodes.yaml`, `sender: kernel`).

#### Two-Phase Interrupt Init

- **Phase 1** — `irq_init()` (called from `cpu_init` inside `kmain`):
  clears the IRQ line table and the MSI vector table. In PIC and LAPIC modes it
  also remaps PIC1 to base vector 32 and PIC2 to base 40, keeping the line masks
  the firmware left.

- **Phase 2** — `irq_late_init(boot_info)` (called from `kmain` after
  `timer_init()`, which runs after `mm_init()`): in IOAPIC mode, calls
  `ioapic_init()`, which needs both `paging_map_4k()` (requires mm/paging up) and
  `boot_info->rsdp` for MADT discovery. In PIC and LAPIC modes this is a no-op.

The LAPIC timer is initialized inside `timer_init()` (phase 1.5) rather than in
either init phase: it calls `lapic_init(hz)`, which maps the LAPIC MMIO page,
enables the LAPIC, sets up LINT0 (LAPIC mode) or masks the 8259 (IOAPIC mode),
and starts the periodic timer.

#### PIC Mode (WASMOS_IRQ_MODE == 0)

`irq_init()` remaps the 8259:
1. PIC1 to base vector 32, PIC2 to base 40.
2. Sets cascade (0x04/0x02) and 8086 mode.
3. Restores the IMR masks read before the remap; `irq_unmask()` opens a line.

PIC EOI: `irq_send_eoi()` sends `PIC_EOI (0x20)` to `PIC1_CMD`, and also to
`PIC2_CMD` for IRQs ≥ 8. EOI is sent by the kernel after dispatching the IRQ
message to the sharers' endpoints, but **only after masking the line** to prevent
level-triggered re-fire before the driver reads the device register.

#### LAPIC Mode (WASMOS_IRQ_MODE == 1)

`lapic_init(hz)`:
1. Reads the LAPIC physical base from `IA32_APIC_BASE MSR (0x1B)`, bits [51:12].
2. Maps one 4 KB MMIO page at kernel VA `0xFFFFFFFF7FE00000` (`KERNEL_MMIO_LAPIC_VA`)
   (the last 2 MiB of the kernel MMIO slot, PDPT slot 509, outside the span
   `device_window_map` hands out, doc 06) with cache-disable flags (`PT_FLAG_PCD`).
3. Enables the LAPIC via the SVR register (bit 8) and sets the spurious vector
   to `0xFF` (255).
4. Programs LVT_LINT0 as ExtINT, unmasked (`0x700`), so the 8259's vectors reach
   the CPU. In IOAPIC mode this step masks all 8259 lines instead
   (`pic_disable()`).
5. Calibrates LAPIC ticks-per-ms using PIT channel 2 in one-shot mode (10 ms
   reference window), then programs the LVT_TIMER in periodic mode at the
   requested `hz`, targeting vector 32 (IRQ_VECTOR_BASE).

The spurious vector 0xFF is installed in the IDT as `isr_lapic_spurious`, which
performs only `iretq` (per Intel SDM Vol 3A §10.9 — no EOI for spurious vectors).

LAPIC EOI: `irq_send_eoi()` calls `lapic_eoi()` (writes 0 to LAPIC EOI register
at offset `0x0B0`) for the timer. A device IRQ of LAPIC mode sets no LAPIC
in-service bit, because it arrives as ExtINT, and is ended with the PIC EOI. Both
are issued from the kernel, not deferred to the driver.

#### IOAPIC Mode (WASMOS_IRQ_MODE == 2)

Builds on LAPIC mode (the timer is identical); every interrupt is ended with
`lapic_eoi()`. `ioapic_init(boot_info)`
(called from `irq_late_init`):

1. **MADT discovery**: reads `boot_info->rsdp + 24` for the XSDT physical
   address; walks XSDT entries looking for the `"APIC"` signature; extracts:
   - type-1 entry: I/O APIC physical base (default `0xFEC00000`)
   - type-2 entries: ISA IRQ source overrides → GSI map (`g_gsi_map[isa_irq] = gsi`)
   - under `WASMOS_SMP`, type-0 entries: the CPUs ([28-smp.md](28-smp.md))

2. **MMIO mapping**: maps the I/O APIC MMIO page at kernel VA `0xFFFFFFFF7FE01000` (`KERNEL_MMIO_IOAPIC_VA`)
   (one page above the LAPIC) using `paging_map_4k()` with cache-disable flags.

3. **RTE programming**: programs all 16 ISA Redirection Table Entries via
   indirect MMIO access (IOREGSEL at offset `0x00`, IOWIN at `0x10`). Each RTE
   is written masked (`bit 16 = 1`), **level-triggered**, active-high, fixed
   delivery to physical LAPIC 0 (BSP), at vector `IRQ_VECTOR_BASE + isa_irq`
   (32–47).

   ISA bus defaults are edge-triggered, but the kernel uses level-triggered for
   all 16 RTE entries because of the mask-based dispatch model: the RTE is
   masked immediately after delivery and unmasked only after the driver reads
   the hardware register (`irq_ack`).  In edge-triggered mode, any rising edge
   that arrives while the RTE is masked is silently discarded.  PS/2 devices
   (i8042 IRQ 1 / IRQ 12) hold the IRQ line HIGH while OBF is set and
   immediately reload OBF from their internal buffer — so the line never
   deasserts between back-to-back bytes.  With level-triggered mode, unmasking
   the RTE re-delivers immediately if the line is still HIGH, correctly draining
   queued bytes.

`irq_configure()` changes one line's trigger and polarity through
`ioapic_configure_irq()`; `pci-bus` uses it to set PCI INTx lines to
level-triggered, active-low. `g_ioapic_lock` serializes the IOREGSEL/IOWIN pair.

Drivers unmask their IRQ line via the `irq_register()` → `irq_unmask()` →
`ioapic_unmask_irq()` path, which clears bit 16 of the
RTE's low word. Re-masking after dispatch (`irq_mask()` → `ioapic_mask_irq()`)
prevents re-fire before the driver reads the device register; the driver
re-enables via `irq_ack()`.

For level-triggered RTEs the LAPIC automatically broadcasts an EOIS (EOI
signal) to all I/O APICs when EOI is written, clearing the Remote IRR bit and
allowing re-delivery once the RTE is unmasked.  No separate IOAPIC EOI write is
needed from software.

#### IRQ Line Table

A line carries up to `IRQ_SHARERS_MAX` handlers. PCI INTx is wire-OR'd: the
chipset routes several devices onto one input, so more than one device can assert
a line and the kernel cannot tell which one did — every sharer must inspect its
own device. ISA lines (keyboard 1, mouse 12, COM1 4, RTC 8) have a single sharer.

```c
typedef struct {
    uint8_t  in_use;
    uint8_t  ack_pending;    /* dispatched to this sharer, awaiting its ack */
    uint32_t owner_context_id;
    uint32_t endpoint;
} irq_sharer_t;

typedef struct {
    uint64_t ack_deadline;   /* tick by which acks must land; 0 = none */
    uint64_t budget_tick;
    uint32_t budget_used;
    irq_sharer_t sharers[IRQ_SHARERS_MAX];
    uint8_t  sharer_count;
    uint8_t  pending_acks;   /* unmask when this reaches 0 */
    uint8_t  throttled;      /* dispatch budget for this tick is spent */
    uint8_t  throttle_logged;
} irq_line_t;

#define IRQ_SHARERS_MAX              4
#define IRQ_ACK_DEADLINE_TICKS       50
#define IRQ_DISPATCH_BUDGET_PER_TICK 64

static irq_line_t g_irq_lines[IRQ_COUNT];
```

The types and constants are in `src/kernel/include/irq_sharing.h`.
`g_irq_lines_lock` guards the table.

`irq_register(context_id, irq_line, endpoint)`:
- Validates policy via `policy_authorize(POLICY_ACTION_IRQ_ROUTE, irq_line)`.
- Verifies the endpoint is owned by `context_id`.
- Re-registration by the same context updates its endpoint in place; a different
  context is **added** as a sharer. It never replaces an existing sharer —
  replacing silently stole the line and stopped the first driver's interrupts.
- Returns `WASMOS_ERR_IRQ_BAD_LINE`, `WASMOS_ERR_IRQ_BAD_ENDPOINT`,
  `WASMOS_ERR_IRQ_NOT_AUTHORIZED`, or, when the line already holds
  `IRQ_SHARERS_MAX` handlers, `WASMOS_ERR_IRQ_LINE_FULL`.
- Unmasks only when no ack is outstanding and the line is not throttled, so a late registration cannot reopen a
  line an earlier sharer has not finished with.

`irq_ack(context_id, irq_line)`:
- Reports that this sharer has looked at its device. Clears that sharer's
  `ack_pending` and unmasks **only when the last outstanding ack lands**.
  Unmasking on the first ack would re-fire the still-asserted line for the
  sharers that have not looked yet.
- Acking with nothing outstanding is a successful no-op: drivers may ack
  defensively, and a deadline expiry may already have cleared it.
- Returns `WASMOS_ERR_IRQ_BAD_LINE` or `WASMOS_ERR_IRQ_NOT_A_SHARER` on failure;
  `irq_unregister` returns the same two.

`irq_unregister(context_id, irq_line)`:
- Drops that sharer and forgives any ack it owed, so a departing driver cannot
  leave the line masked for the others. Masks only when the last sharer leaves.
- With `IPC_CONTEXT_KERNEL` it drops every sharer on the line.

`irq_release_context(context_id)` drops every route held by a dying context;
process teardown calls it before releasing the context's endpoints. Without it a
reaped driver left a slot pointing at a dead endpoint, and any ack it owed kept
the line masked permanently.

#### IRQ Dispatch

`x86_irq_handler(vector)` runs in interrupt context from the ISR stub:
1. Computes `irq_line = vector - IRQ_VECTOR_BASE`.
2. In PIC and LAPIC modes: checks lines 7 and 15 for a spurious IRQ (reads ISR
   from PIC1/PIC2; discards if the corresponding ISR bit is clear).
3. For IRQ0 (timer), calls `timer_handle_irq()`.
4. If the line has sharers and `irq_line != 0`, masks it. The line stays masked
   until every sharer has acked.
5. Charges the line's per-tick dispatch budget (`IRQ_DISPATCH_BUDGET_PER_TICK`).
   Exceeding it throttles the line for the rest of the tick and logs once. This
   bounds an assertion that no sharer clears: such a line re-fires on every
   unmask, which livelocks a single-CPU system outright and burns one CPU on an
   SMP one. Throttling turns that into bounded overhead plus a diagnostic naming
   the line.
6. Sends `WASMOS_IPC_IRQ_EVENT_TYPE (0xFF00)` to **every** sharer, counting one pending
   ack per successful send. A send that fails (full endpoint queue) is not
   counted, so an unreachable sharer cannot strand the line; if no send
   succeeded the line is reopened immediately.
7. Stamps `ack_deadline`. The IRQ0 path runs `irq_sharing_tick()` once per
   global tick, which force-completes acks past their deadline and releases throttled lines, so one
   wedged driver cannot disable a shared device for its co-sharers.
8. Calls `irq_send_eoi(irq_line)`: PIC EOI in mode 0 and for device lines in
   mode 1, `lapic_eoi()` in mode 2 and for IRQ0 in mode 1.

The event carries the line in `request_id` and `arg0`, and its source is
`IPC_ENDPOINT_NONE`. After the EOI, `x86_timer_irq_handler` calls
`process_preempt_from_irq()`, which may rewrite the interrupted frame.

---

### Message-Signalled Interrupts

**Source**: `msi_vectors.c`, `arch/x86_64/msi_x86_64.c`, `mmio.c`,
`src/services/pci_bus/pci_bus.c`

An MSI is a device-initiated memory write carrying a vector number, not a wire.
Every constraint the INTx model above is built around disappears:

| | INTx line | MSI vector |
|---|---|---|
| Owners | up to `IRQ_SHARERS_MAX`, wire-OR'd | exactly one |
| Trigger | level; masked on dispatch | edge |
| Driver epilogue | read device register, `irq_ack` to unmask | none |
| Failure mode of a wedged driver | line stays masked for co-sharers | none — nothing is masked |
| Identifying the source | read a device status register | the vector itself |

```c
#define MSI_VECTOR_BASE  48    /* directly above the 16 IRQ lines */
#define MSI_VECTOR_COUNT 16
```

An MSI reaches its driver as `WASMOS_IPC_MSI_EVENT_TYPE` (0xFF01,
`abi/opcodes.yaml`, `sender: kernel`).

Vectors 48–63 have ISR stubs (`x86_msi_stub_table`, `DECL_MSI` in `cpu_isr.S`)
and IDT gates installed alongside the IRQ ones, but only when a LAPIC exists to
receive the message write. In `WASMOS_IRQ_PIC` mode `msi_alloc` returns
`WASMOS_ERR_MSI_UNSUPPORTED` rather than handing out an undeliverable vector. Its
other failures are `WASMOS_ERR_MSI_BAD_ENDPOINT` and
`WASMOS_ERR_MSI_NO_VECTORS`; `msi_free` returns `WASMOS_ERR_MSI_BAD_VECTOR` or
`WASMOS_ERR_MSI_NOT_OWNER`.

#### Ownership Split

Three parties, each holding exactly the authority its half needs:

- **Kernel** owns the vector namespace. `msi_alloc(context_id, endpoint, …)`
  binds the lowest free vector to an endpoint **the caller owns**, and returns
  the interrupt-controller address/data pair that raises it. It has no PCI
  knowledge and never touches a device.
- **pci-bus** owns configuration space for drivers. It walks the capability
  list (`0x11` MSI-X, `0x05` MSI), writes the address/data pair into the
  device, sets `INTX_DISABLE` and bus-mastering. It reaches config space only
  through the kernel (`pci_config_read` / `pci_config_write`, capability
  `pci.config`), which serialises the 0xCF8/0xCFC port pair; device-manager
  grants a driver an I/O-port range covering its own BAR only. The kernel
  itself writes config space for one thing: quiescing a dead driver's function
  ([Capability and Policy](10-capability-and-policy.md), "Device Quiesce").
- **Driver** orchestrates: allocates its vectors, asks pci-bus to program them
  (`PCI_IPC_MSI_BIND`), then tells the device which vector serves which queue —
  a register write inside its own I/O window.

The split exists so the endpoint-ownership check survives. A "route on behalf
of" host call, letting pci-bus bind a vector to someone else's endpoint, would
have removed it.

#### Message Encoding

```
address = 0xFEE00000 | (destination_id << 12) | (RH << 3) | (DM << 2)
data    = (trigger_mode << 15) | (level << 14) | (delivery_mode << 8) | vector
```

Physical destination mode, no redirection hint (RH = DM = 0), fixed delivery,
edge trigger — so `data` reduces to the bare vector. Destination is LAPIC 0
(the BSP), matching `ioapic_program_rtes()`; steering interrupts at other CPUs
is a scheduling decision the system does not make yet.

#### Dispatch

`x86_msi_handler(vector)` looks the vector up, sends `WASMOS_IPC_MSI_EVENT_TYPE` with
`arg0` = the table entry index (`vector - MSI_VECTOR_BASE`), and calls `lapic_eoi()`. That is the whole
handler: no mask, no ack, no deadline, no dispatch budget. A vector that fires
while unallocated is dropped rather than delivered to a recycled endpoint id;
`msi_release_context()` runs at process teardown next to `irq_release_context()`.

`msi_init()` resets the vector table to all-free and runs once, on the BSP, from
interrupt-controller setup (`irq_x86_64.c`). An AP takes no part in it: it loads
the shared IDT, whose MSI gates already exist, in `x86_ap_cpu_init`, and a
second `msi_init` would free vectors drivers hold.

#### MMIO Access for Bus Drivers

An MSI-X table lives in a device BAR, so binding an entry is a memory write.
`wasmos_phys_map` maps only firmware ACPI table memory, never a device
register, so the `mmio_write32` host call (`mmio_write32_phys` in `mmio.c`)
exists for that one job. It is gated by the `mmio.map` capability **and** refuses
a zero or misaligned address and any address overlapping system RAM
(`pfa_range_overlaps_ram()`, which answers from every RAM run the physmap
maps, kept separately from the allocator's free list; doc 06, System-RAM
Gate). The page is mapped uncached at a
reserved scratch VA (`KERNEL_MMIO_SCRATCH_VA`, `0xFFFFFFFF7FE02000`) for the duration of the write. The result is an MMIO poke,
not an arbitrary physical-memory write.

---

### Exception Handling

**Source**: `cpu_x86_64.c`

#### Page Fault Classification

`x86_page_fault_handler(error_code, frame)`:
1. Reads CR2 (faulting address).
2. For a not-present supervisor fault in the linear-memory window, copies the
   missing kernel-root entry into the current root
   (`paging_sync_linmem_window`) and retries.
3. Retries a fault on a stale linear-memory slot page.
4. Calls `mm_handle_page_fault(context_id, cr2, access, 0)`, with the
   error code translated to `MM_FAULT_*` bits, to attempt demand-paging
   resolution.
5. If unhandled and the fault came from user mode (CS bits [1:0] == 3),
   classifies the reason:

```c
typedef enum {
    PF_REASON_UNMAPPED = 0,    // page not present
    PF_REASON_WRITE_VIOLATION, // present but write on read-only
    PF_REASON_EXEC_VIOLATION,  // present but NX violation
    PF_REASON_USER_TO_KERNEL,  // user CR2 address outside [USER_VA_MIN, USER_VA_MAX)
    PF_REASON_PROTECTION,      // other present-page violation
} pf_reason_t;
```

```c
#define USER_VA_MIN 0x0000008000000000ULL
#define USER_VA_MAX 0x0000010000000000ULL
```

The tests run in the order user-to-kernel, unmapped, exec, write, protection.

On unhandled user fault: logs `[fault] user-pf pid=N reason=X err=... cr2=... rip=...`,
emits any ring3 test markers, calls
`process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED)`, then
`process_yield(PROCESS_RUN_EXITED)`.

#### User Exception Handler

`x86_user_exception_handler(vector, frame)` handles non-PF user exceptions.
Only vectors in `{0, 1, 4, 6, 7, 12, 13, 17}` are caught:

| Vector | Fault                    |
|--------|--------------------------|
| 0      | #DE divide error         |
| 1      | #DB debug                |
| 4      | #OF overflow             |
| 6      | #UD invalid opcode       |
| 7      | #NM device not available |
| 12     | #SS stack segment        |
| 13     | #GP general protection   |
| 17     | #AC alignment check      |

All other vectors return -1 and escalate to the kernel panic path. On a caught
user exception: logs `[fault] user-exc pid=N vector=N rip=...`, emits any
ring3 test markers, sets exit status -11, and yields.

#### Kernel Panic

`x86_exception_panic_frame(vector, frame)` is the unhandled exception path:
1. Reads CR2 (for #PF) and CR3.
2. Extracts `err`, `rip`, `cs`, `rflags` from the interrupt frame.
3. Dumps registers to serial via `serial_printf_unlocked`.
4. If RIP is within `[__kernel_start, __kernel_end]`, dumps 16 bytes at RIP.
5. Calls `panic_render_screen()` which writes a structured panic screen to the
   framebuffer (vector, registers, CR2/CR3, pid, process name, stack range,
   kernel text range, framebuffer info if available).
6. Calls `kpanic("cpu_exception", ...)`, which stops the other CPUs with an NMI
   and halts.

#### NMI

`isr_nmi` calls `x86_nmi_handler`. It first services a pending TLB shootdown
request for this CPU ([28-smp.md](28-smp.md), *MM/TLB Safety Contract*); any other
NMI is the panic stop request and goes to `kpanic_nmi`, which captures the
interrupted state and halts the CPU.

---

### Syscall Gate

Vector `0x80` is installed with `IDT_TYPE_INTERRUPT_GATE_USER` (DPL 3),
making it callable from ring-3 userspace via `int 0x80`. The handler
`isr_syscall_128` in `cpu_isr.S` saves the register frame and calls the
kernel syscall dispatcher in `syscall.c`.

The gate serves the native ring-3 ELF probes (see `ring3_native.ld`) and WASM
guests: compiled guest code runs in ring 3 and each host-call stub is
`mov eax, nr; int 0x80; ret` (`arch/x86_64/warp_ring3_arch.h`).

---

### NXE (No-Execute Enable)

`cpu_init()` reads `IA32_EFER_MSR (0xC0000080)` and sets the NXE bit
`(1 << 11)` if not already set. This enables the NX bit in page table entries,
which is used by the paging layer to mark non-executable regions.

---

### Initialization Sequence

`cpu_init()` is called from `kmain()` after early serial and framebuffer setup and
before `mm_init()`:

```
cpu_init()                              ← phase 1
  ├─ x86_write_msr(IA32_EFER, NXE enabled)
  ├─ x86_cpu_enable_kernel_simd() ← CR0/CR4/MXCSR
  ├─ tss_init()    ← fill IST stacks, write canary, install TSS in GDT
  ├─ gdt_install() ← lgdt, far-lretq to reload CS, ltr TSS
  ├─ idt_install() ← install exception stubs 0–31, lidt
  ├─ install IRQ stubs 32–47 (IRQ0 on IST1)
  ├─ install syscall gate at vector 0x80 (DPL 3)
  ├─ [WASMOS_IRQ_MODE >= 1] install MSI stubs 48–63 and isr_lapic_spurious at 255
  ├─ IA32_GS_BASE ← &g_cpus[0]
  └─ irq_init()
       ├─ clear g_irq_lines[]
       ├─ [mode 0/1] PIC remap, firmware masks kept
       └─ msi_init()

mm_init() + further kernel init ...         ← paging/physmem ready

timer_init(WASMOS_SCHED_TICK_HZ = 250)      ← phase 1.5
  ├─ [mode 0] PIT channel 0 → sq-wave 250 Hz, irq_unmask(0)
  └─ [mode >= 1] lapic_init(250)
       ├─ lapic_map()       ← paging_map_4k at 0xFFFFFFFF7FE00000
       ├─ lapic_enable()    ← SVR write, MSR global enable
       ├─ [mode 1] LVT_LINT0 = ExtINT; [mode 2] pic_disable()
       └─ lapic_timer_set_hz(250) ← calibrate via PIT ch.2, program LVT_TIMER

irq_late_init(boot_info)                    ← phase 2
  └─ [mode 2] ioapic_init(boot_info)
       ├─ madt_parse()      ← RSDP → XSDT → "APIC" table, GSI overrides
       ├─ ioapic_map()      ← paging_map_4k at 0xFFFFFFFF7FE01000
       └─ ioapic_program_rtes() ← 16 RTEs, all masked, vectors 32–47

arch_irq_enable()                           ← sti
```

After `cpu_relocate_tables_high()`: GDTR, IDTR, and TR are reloaded with
higher-half virtual addresses.

The per-CPU control primitives are static inlines in
`include/arch/x86_64/arch_cpu.h`, reached through `include/arch/arch_cpu.h`:
`arch_irq_enable()` / `arch_irq_disable()` (`sti` / `cli`),
`arch_irq_save()` / `arch_irq_restore()` (RFLAGS save + `cli` / `popfq`),
`arch_wait_for_interrupt()` (`sti; hlt`, relying on the `sti` interrupt
shadow), `arch_halt_forever()` (`cli; hlt` loop) and `arch_cpu_relax()`
(`pause`). Code outside `arch/` uses only these, never inline `cli`/`sti`/`hlt`.

---

### Structural Invariants

1. **All exception gates are DPL 0.** User code cannot invoke exception
   vectors directly; the only DPL-3 IDT gate is vector 0x80.

2. **IRQ0 runs on IST1.** The timer interrupt has its own stack regardless of
   the interrupted stack pointer, preventing stack confusion on preemption of
   ring-3 code.

3. **EOI semantics depend on mode.** In PIC mode (`WASMOS_IRQ_MODE == 0`), EOI
   is sent by the kernel from the interrupt handler (after masking the line and
   dispatching the IPC message). In IOAPIC mode, `lapic_eoi()` is sent by the
   kernel at the end of `x86_irq_handler`. LAPIC mode uses `lapic_eoi()` for the
   timer and the PIC EOI for device lines. No separate driver EOI is required. Non-timer IRQ lines are masked at dispatch time to prevent
   re-fire; the driver re-enables via `irq_ack()` → `irq_unmask()`.

4. **IST1 canary.** `g_irq0_ist_canary` is written at the bottom of the IST1
   stack. The `isr_irq_0` stub (`cpu_isr.S`) checks it and panics through
   `x86_irq_ist_corrupt` on an overflow. It covers the BSP's stack only.

5. **GDT TSS entry is a 16-byte system descriptor.** Entries 5 and 6 together
   form one TSS descriptor (the 64-bit system descriptor format). `ltr 0x28`
   loads the full TSS.

6. **Higher-half relocation is done before `sti`.** Interrupts remain disabled
   until after `cpu_relocate_tables_high()` and `arch_irq_enable()`
   are called from `kmain`.

7. **IOAPIC init deferred after `mm_init()`.** `paging_map_4k()` needs the
   physmem allocator for page-table pages. `ioapic_init()` (and `lapic_map()`)
   are therefore called after `mm_init()`, not from the early `cpu_init()`
   path.
