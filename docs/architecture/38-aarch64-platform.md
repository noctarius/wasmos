## aarch64 Platform (QEMU `virt`)

> **Documentation status: Implemented reference.** Describes the aarch64 port as
> it runs in the source tree; open work is listed under *Deferred Work* and in
> the issues labelled `arch:aarch64`.

**Related**: [04-boot-and-handoff.md](04-boot-and-handoff.md) (the UEFI loader
both architectures share), [05-x86-cpu-architecture.md](05-x86-cpu-architecture.md)
(the x86_64 counterpart of this document),
[06-memory-management.md](06-memory-management.md),
[16-device-manager-and-bus-enumeration.md](16-device-manager-and-bus-enumeration.md),
[20-graphics-framebuffer-and-compositor.md](20-graphics-framebuffer-and-compositor.md).

---

### Target

The aarch64 port targets QEMU's `virt` machine, booted by edk2 (AAVMF), with a
GICv3 (`-M virt,gic-version=3`, the harness default) or a GICv2
(`gic-version=2`, the GIC KVM gives a guest on a GICv2 host such as the
Raspberry Pi 4's GIC-400). One kernel image drives either. It runs under
Hypervisor.framework on Apple Silicon (`-accel hvf -cpu host`, GICv3 only) and
under TCG on CI's aarch64-linux runner. Bare-metal hardware is out of scope.

| Aspect | aarch64 | x86_64 for comparison |
|---|---|---|
| Configuration | `configs/aarch64_warp_{single,smp}_defconfig` | two defconfigs |
| CPUs | single or SMP (PSCI `CPU_ON`) | single or SMP (INIT-SIPI-SIPI) |
| WASM runtime | WARP (AOT and JIT) | WARP (AOT and JIT) |
| Loader | `BOOTAA64.EFI` | `BOOTX64.EFI` |
| Interrupts | GICv3 + ITS (MSI/MSI-X as LPIs), or GICv2 or GICv3 + GICv2m (MSI/MSI-X as SPIs) | LAPIC/IOAPIC (or PIC) |
| Timer | EL1 virtual timer | LAPIC timer (or PIT) |
| PCI config | ECAM from the ACPI MCFG | port 0xCF8 |
| Console | PL011 (ACPI `ARMH0011`) | 16550 on COM1 |
| Clock | PL031 or UEFI runtime services (Kconfig) | CMOS |
| Display | virtio-gpu (ramfb selectable) | bochs VBE (virtio-gpu selectable) |
| Keyboard, mouse | virtio-input | PS/2 |
| Boot disk | virtio-blk | ATA |
| Power off | PSCI `SYSTEM_OFF` | ACPI |

Everything CPU- or platform-specific sits behind the arch interface headers
(`src/kernel/include/arch/*.h`), implemented in `src/kernel/arch/aarch64/`; every
per-architecture build and QEMU value is one entry of `ARCHES` in
`scripts/buildgen/toolchains.py` (toolchain triples, objcopy targets, firmware,
the machine, display and input devices). The UEFI loader is built for the
`aarch64-unknown-windows` triple: clang has no aarch64 UEFI triple, and that
target emits the PE/COFF lld-link needs with the AAPCS64 calling convention UEFI
uses.

### Boot and Exception Levels

The loader is the same `src/boot/boot.c` as on x86_64
([04-boot-and-handoff.md](04-boot-and-handoff.md)). Two aarch64 differences
matter after it: the firmware's GOP on a virtio GPU is blit-only, so the loader
allocates the scanout itself, and a loader built with `WASMOS_RTC_EFI` calls
`SetVirtualAddressMap` with every UEFI runtime region in the kernel's EFI
runtime span, which is what lets the kernel call the firmware's clock later
(`efi_runtime_services` in `boot_info`; doc 04, Runtime Services Handover). It
calls `SetVirtualAddressMap` only when every runtime region fits that span
(`efi_runtime_region_reachable`, `src/boot/efi_runtime_map.h`): ending, without
wrapping, at or below `KERNEL_EFI_RUNTIME_BYTES` (64 GiB, see Memory Layout).
The kernel then maps each region there by its memory type before the first
call (`efi_rtc_init`), so only the firmware's MMIO regions are Device memory.

`entry.S` drops from EL2 to EL1 when entered at EL2, builds its bootstrap
tables, enables the MMU and calls `kmain`. The kernel runs at EL1 and user space at
EL0: an `SVC` from EL0 enters `syscall_dispatch` (number in `x8`, result in
`x0`), and EL0 exceptions land on the per-CPU kernel entry stack
(`cpu_set_kernel_stack`, the counterpart of x86_64's `TSS.rsp0`). The vectors
(`vectors.S`) save the FP/SIMD state as well as the general registers, and every
context resumes through `ERET` (`context_switch.S`); an EL0 context resumes
with the whole FP/SIMD register file its preemption recorded
([Threading and Lifecycle](08-threading-and-lifecycle.md), "FP/SIMD state"). Loaders of native code sync
the instruction cache before running it. The native ring-3 syscall ABI is the
shared `wasmos/syscall_native.h` with a per-arch trap stub (`svc #0`): the number
in `x8`, arguments in `x0`..`x5`, results in `x0` and `x1`. `x1` is thus both
argument 1 and the secondary return, where x86_64 pairs the secondary return
(`RDX`) with argument 2 -- a handler that clears it early must latch every
argument first. The ring-3 self-test suite (`WASMOS_RING3_SMOKE`,
`run-qemu-ring3-test`) runs A64 counterparts of x86_64's smoke process and
fault probes (`arch/aarch64/ring3_probes_aarch64.S`), which `terminate_el0`
classifies by exception class.

`SCTLR_EL1` is its RES1 bits plus M, C and I (`entry.S`): A, SA and SA0 are
clear, so an unaligned Normal-memory access and an unaligned EL0 stack pointer
do not fault. An unaligned exclusive (`LDXR`) does not fault deterministically
under QEMU's TCG or HVF either, so the alignment probe branches to a misaligned
PC (EC 0x22), the one alignment fault every implementation raises. A test of
an EL0 fault therefore never relies on an unaligned data access.

### Memory Layout

`TCR_EL1` selects 48-bit VAs with the 4 KiB granule in both halves, so the
four translation levels index exactly as x86_64's PML4/PDPT/PD/PT and the slot
geometry is shared (`src/kernel/include/arch/aarch64/vm_layout.h`):

- TTBR0 holds a process's address space: slot 0 the low identity slot, slot 1
  the user slot. A user root is a TTBR0 table only.
- TTBR1 is shared by every address space and holds the kernel. L0[511]
  holds, by level-1 entry: the kernel image alone at
  `0xFFFFFF8000000000 + its load address`, 4 KiB pages by section (`.text`
  read-only and executable at EL1, `.rodata` read-only, `.data`/`.bss`
  read/write, all global); the EFI runtime span (`KERNEL_EFI_RUNTIME_VA`,
  `0xFFFFFF9000000000 + phys`, 64 GiB), which `efi_rtc_init` fills by region
  type; the platform-device span (`KERNEL_DEVICE_MAP_VA`,
  `0xFFFFFFA000000000 + phys`, 128 GiB); then the framebuffer alias, driver
  register windows, the per-bus ECAM window and the MMIO scratch page. The
  per-app linear-memory windows lie below. L0[510] holds the physmap: every
  RAM frame at `0xFFFFFF0000000000 + phys`, 4 KiB pages, never executable,
  through which the kernel reaches allocated frames whatever their address
  ([06-memory-management.md](06-memory-management.md), Address Space
  Layout).
- The kernel's own devices -- the GIC distributor, redistributors and GICv2
  CPU interface, the ITS, the GICv2m frame, the console UART and the
  diagnosis doorbell -- are reached through `kernel_device_map(phys, bytes)`
  (`arch/aarch64/device_map.h`): Device-nGnRE, read/write, never executable,
  at `KERNEL_DEVICE_MAP_VA + phys`, mapped page by page on first use and never
  unmapped. It refuses RAM, physical 0 and anything ending past the span's
  128 GiB, so a device anywhere the platform places it below 128 GiB is
  reachable. Until `paging_init`, the console UART is reached through
  `entry.S`'s bootstrap window, whose first GiB
  (`KERNEL_BOOTSTRAP_DEVICE_BYTES`) is Device-nGnRE. `paging_init` maps it at
  its `kernel_device_map` address in the new tables before it loads them and
  hands the console that VA as the first step after the TTBR1 switch
  (`map_boot_console`), so no log line or fault dump ever writes to the
  unmapped bootstrap address.
- `entry.S` maps its bootstrap window as 1 GiB blocks; `paging_init` replaces
  them with the image's 4 KiB pages and the spans above. The TTBR1 switch
  changes block sizes under live translations, so it runs
  `aarch64_switch_ttbr1` (`vectors.S`) through its TTBR0 identity alias with
  IRQs masked, touching no TTBR1 address until the old entries are
  invalidated: an access that hits a mix of old and new kernel-half entries of
  different block sizes is a TLB conflict abort (ARM ARM D8.16.2).

Page-table updates follow break-before-make, and TLB maintenance is broadcast
(`TLBI ...IS`). Every root carries an 8-bit ASID (`TCR_EL1.AS = 0`, `A1 = 0`)
and a root value is the TTBR0 value, so a root switch keeps the other roots'
translations. Every TTBR0 leaf is non-global, since even a supervisor mapping
in the low or user slot may differ between roots; TTBR1 leaves are global. The
kernel root has ASID 0. A destroyed root's ASID is reused only after a
full invalidation, and roots created while every ASID is taken share ASID 255,
which is dropped on each switch into it (`paging.c`, `context_switch.S`;
`debug.asid_test=1`, `tests/test_tlb_shootdown.py`). Aborts decode into
`MM_FAULT_*` masks and reach `mm_handle_page_fault`, the same path as x86_64 page
faults (`paging.c`).

### Interrupts and Timer

The GIC delivers device interrupts as SPIs and the tick from the EL1 virtual
timer (`timer_aarch64.c`). One interface (`gic_aarch64.h`) has two backends, a
GICv3 (`gicv3_aarch64.c`) and a GICv2 (`gicv2_aarch64.c`, which also drives a
GICv1); the front end (`gic_aarch64.c`) chooses one in `gic_init`, before any
secondary CPU starts, from the GIC version the MADT's GICD entry declares, or,
where it declares none or one the kernel does not know, from the distributor's
`GICD_PIDR2.ArchRev` (`gic_select_version`). Each backend is a table of functions; the
distributor's common part -- disabling the SPIs, an SPI's priority, group and
trigger, enable and disable -- is the front end's.

The GIC's addresses come from the ACPI MADT (`acpi_madt_gic`,
`acpi_tables_aarch64.c`): the distributor, the ITS, the GICv2 CPU interface
(the GICC entries' Physical Base Address) and, on a GICv3, each CPU's
redistributor -- in every GICR discovery range, or at the frame the CPU's GICC
entry names. The GIC is therefore brought up in `irq_late_init`, once the memory manager's direct
map reaches the tables, rather than in `cpu_init`; `timer_init` runs before it
and only programs the boot CPU's timer, whose PPI `irq_late_init` enables after
`gic_init` (interrupts are masked until both have run). A MADT that names no
GIC leaves QEMU virt's addresses.

| | GICv3 (IHI 0069) | GICv2 (IHI 0048B) |
|---|---|---|
| CPU interface | `ICC_*` system registers | memory-mapped `GICC_*` at the MADT's GICC base, banked per CPU |
| SGI/PPI state | each CPU's redistributor | the banked distributor words (`GICD_*R0`) |
| SGIs | `ICC_SGI1R_EL1` / `ICC_SGI0R_EL1` | `GICD_SGIR`, to every interface but the sender's |
| SPI target | `GICD_IROUTER`, the boot CPU's affinity | `GICD_ITARGETSR`, the boot CPU's interface bit |
| CPUs | no bound | at most eight interfaces (`GICD_TYPER.CPUNumber`); `smp_init` starts no more |
| MSI | ITS (LPIs), else a GICv2m MSI frame (SPIs) | GICv2m MSI frame (SPIs) |

A GICv2 CPU's interface number need not follow its MPIDR: each CPU reads its
own bit from the banked, read-only `GICD_ITARGETSR0..7` in `gic_cpu_init`
(`cpu_local()->arch.gic_cpu_target`). `GICC_EOIR` takes back the whole
`GICC_IAR` value, an SGI's source CPU included, so the backend keeps it per CPU,
apart for the IRQ and the FIQ path.

A GICv2's interrupt groups depend on the view the kernel has
(`gicv2_groups_aarch64.h`). The boot CPU writes its banked `GICD_IGROUPR0` and
reads back the SGI bits alone, since an unimplemented PPI reads as zero (a
GIC-400 has none of PPIs 16..24). Where the writes stick (no Security
Extensions, as QEMU `virt`'s and KVM's virtual GICv2, or the Secure view) every
interrupt is Group 1 but the stop SGI, the diagnosis SGI and the diagnosis
doorbell SPI. Where every interrupt stays Group 1 they are IRQs. In both, both
groups are enabled with `GICC_CTLR.AckCtl`, so `GICC_IAR` acknowledges either
group on either path: the IRQ path handles the stop and diagnosis interrupts,
and a Group 1 interrupt the FIQ path acknowledged goes to the IRQ
dispatch, or is made pending again where the interrupted context masked IRQs.
Where the kernel sees one group it cannot change (the Non-secure view of a
GIC-400 behind TF-A, `GICD_IGROUPRn` RAZ/WI), bit 0 of `GICD_CTLR` and
`GICC_CTLR` enables it. SPIs are configured into the enabled group, `GICC_CTLR` keeps the firmware's
bypass-disable bits, and `GICD_SGIR.NSATT` is set only for a Secure write of a
Group 1 SGI.

An `irq_line` in `irq.h` is the GIC INTID on aarch64; routing goes through the
same arch-neutral sharing layer as on x86_64, with a slot table in
`irq_aarch64.c` (`IRQ_SPI_SLOTS` = 16, slot 0 unused, so 15 SPIs at once). The PL011 routes its SPI, and a PCI driver on its INTx
fallback routes the SPI its pin raises. Firmware leaves a function's Interrupt
Line register unknown (0xFF), so the configuration-space read routes the pin
the way x86 firmware does before boot: swizzled through the bridges above the
function (`pci_intx.h`) to the host bridge, whose INTA..INTD are QEMU `virt`'s
SPIs 3..6, and the INTID written to the register (`pci_cfg_aarch64.c`). Above
the kernel the line is read as on x86_64.

MSI and MSI-X go through the MSI controller the MADT describes
(`msi_aarch64.c`), which the GIC version does not decide: QEMU `virt` builds a
GICv3 with an ITS under TCG or KVM, a GICv3 with a GICv2m frame and no ITS
under HVF (QEMU 11.2), and a GICv2 with a GICv2m frame. On a GICv3 that has one it is the ITS
(`its_aarch64.c`): vector slot
`i` is EventID `i` and LPI 8192 + `i`, and the DeviceID is the requester id of
the PCI function the calling driver's spawn profile names
(`pci_function_of_context`). An ITS is chosen over a frame the MADT also
names, and one that fails to initialise leaves MSIs unsupported. Otherwise it is the GICv2m MSI frame the MADT
names (`gicv2m_aarch64.c`; the GIC MSI frame entry, with the SPI range from the
entry when its flags select it, else from the frame's `MSI_TYPER`): slot `i` is
the frame's SPI `first + i`, edge-triggered and routed to the boot CPU, and the
message is that INTID written to `MSI_SETSPI_NS`. Those SPIs are the MSI
layer's: `irq_register` and `irq_configure` refuse them as lines, and dispatch
hands them to the vector table before the line table. Either way `msi_alloc`
keeps its ABI across architectures and GICs; a caller that drives no function
gets `msi.NO_FUNCTION`. The
virtio drivers that take interrupts -- block, net, rng, input, gpu, snd -- bind
MSI-X. The virtio console (`char/virtio_serial`) binds one for its control and
named-port receive queues; its transmit queues, the kernel log's among them,
select `VIRTIO_MSI_NO_VECTOR` and have their buffers reclaimed from the used
ring when one is needed.

### SMP

With `WASMOS_SMP` the boot CPU starts the others through PSCI `CPU_ON`
(`smp_aarch64.c`), over the same conduit as `SYSTEM_OFF`; the neutral contract
is [28-smp.md](28-smp.md).

- **Discovery.** `smp_init` reads every enabled GICC entry of the ACPI MADT
  into `g_cpus[]`; the boot CPU, matched by MPIDR, keeps slot 0.
- **Entry.** A secondary starts at `_start_secondary` (`entry.S`) at its
  physical address with the MMU off, `x0` naming a boot block the boot CPU
  cleaned to the point of coherency: the kernel's own TTBR0 and TTBR1 (built by
  `paging_init`, not the bootstrap tables), its stack and its `cpu_id`. It takes
  the same EL2-to-EL1 path and MAIR/TCR setup as the boot CPU (shared macros),
  turns the MMU on and calls `smp_ap_c_entry`.
- **Per-CPU interrupt state.** On a GICv3 each CPU finds its own
  redistributor through the MADT (its GICR ranges, or its GICC entry) by
  matching MPIDR against `GICR_TYPER` (`gic_cpu_init`) and records it in
  `cpu_local()->arch.gicr_base`; on a GICv2 it records its CPU-interface bit.
  Each enables its own virtual-timer PPI, so every CPU runs its own scheduler
  tick. SPIs are routed to the boot CPU and the ITS collection targets its
  redistributor, as x86_64 keeps device interrupts on the BSP. A GICv2 serves
  at most eight CPUs; `smp_init` reports and never starts a CPU past
  `gic_max_cpus`.
- **Order.** ISA features (`cpu_isa_features`), GIC CPU interface (and
  redistributor), scheduler state (`process_ap_init`), idle thread, timer, then
  `started` with release ordering, as on x86_64. The boot CPU starts the
  secondaries one at a time, because they share the boot block, and gives each
  a second before reporting it absent and starting no further CPU. A secondary
  that lacks a frozen ISA feature or its redistributor parks and publishes
  `arch.refused` instead of `started`; it has consumed the boot block, so the
  boot CPU reports it and starts the next one.
- **Stopping.** `arch_stop_other_cpus` raises SGI 1 on every other CPU, which
  hands its frame to `kpanic_nmi`. Where the kernel owns the interrupt
  groups the SGI is Group 0 and arrives as an FIQ: on a GICv3 with one security
  state (`GICD_CTLR.DS = 1`, QEMU `virt`), and on a GICv2 whose
  `GICD_IGROUPR0` takes the kernel's write -- one without the Security
  Extensions, as QEMU `virt`'s and KVM's virtual GICv2 are -- with
  `GICC_CTLR.FIQEn`.
  The kernel masks only `PSTATE.I`, and every exception handler unmasks F on
  entry, so like x86_64's NMI the stop reaches a CPU spinning with interrupts
  off. Its priority (0x40) is above every IRQ's (0x80), so it also reaches a
  CPU stuck in a handler before the end of interrupt, which the GIC holds at
  that interrupt's priority (`tests/test_kpanic_stop.py`, boot option
  `debug.kpanic_stop_test=1` and `=2`).
  With two security states Group 0 is the secure world's and the stop is an
  ordinary Group 1 SGI, masked with IRQs; a GICv2 seen from the Non-secure
  side (`GICD_IGROUPRn` RAZ/WI) gets the same fallback, with the one group it
  exposes enabled through bit 0 of `GICD_CTLR` and `GICC_CTLR`.
- **Diagnosis.** A diagnosis request (doc 25, "Diagnosis Requests and the
  Per-CPU Block") reaches the boot CPU through the diagnosis doorbell and the
  other CPUs through SGI 2 (`GIC_SGI_DIAG`), each of which records its own
  frame and backtrace and returns. Both are configured as the stop SGI is:
  Group 0, an FIQ, where the kernel owns the groups, at priority 0x60 -- below
  the stop's, so a panic's stop preempts a diagnosis, and above every IRQ's --
  and Group 1 where it does not.
- **TLB.** Every invalidation is broadcast (`TLBI ...IS`), so
  `paging_invalidate_range_all` needs no shootdown request
  ([28-smp.md](28-smp.md), MM/TLB Safety Contract).

Under `-accel hvf` the CPUs are real Apple cores with the architecture's weak
memory ordering (no TSO), so an ordering bug reproduces locally; under CI's TCG
the vCPUs are host threads (MTTCG), equally unordered.

### PCI

`pci_cfg_aarch64.c` reaches configuration space through ECAM, with the base
from the ACPI MCFG, mapping each bus's 1 MiB on first use. edk2 on aarch64
leaves a function's I/O and memory decode off; pci-bus enables decode for the
BARs a function implements at an assigned address. Device identity, BAR region
grants and the quiesce of a dead driver's function are as on x86_64.

### ACPI and Devices

acpi-bus parses QEMU virt's DSDT, which lists only `ACPI0007`, `ARMH0011`
(PL011), `QEMU0002` (fw_cfg), `LNRO0005` (virtio-mmio), `PNP0C0F`,
`PNP0A08`, `ACPI0013` and `PNP0C0C`. Devices the DSDT omits are published from
a board table (`acpi_board_devices` in `src/services/acpi_bus/`), keyed on QEMU's
OEM ID (`BOCHS `) plus the presence of a GTDT; the PL031 clock is one. Their
addresses and interrupts come from the machine's device tree
(`qemu-system-aarch64 -M virt,dumpdtb=f`).

Driver selection is per architecture: `scripts/initfs.<arch>.toml`,
`scripts/initfs/devmgr/rules/default.<arch>.rules` (bootstrap) and
`scripts/system/devmgr/rules/default.<arch>.rules` (runtime). On aarch64 the
boot disk is virtio-blk, so its driver and rule are in the initfs; the PS/2,
CMOS, 16550 and bochs rules are x86_64's alone.

| Device | Identity | Driver (`src/drivers/`) |
|---|---|---|
| PL011 UART | ACPI `ARMH0011`, 0x09000000, INTID 33, SPCR console | `tty/pl011` (as `sin`) |
| PL031 RTC | board table, 0x09010000 | `rtc/pl031` (Kconfig default) |
| UEFI clock | runtime services | `rtc/efi` (`WASMOS_RTC_EFI`) |
| fw_cfg | ACPI `QEMU0002` | `gpu/ramfb` (declines without `etc/ramfb`) |
| virtio-gpu | PCI `1AF4:1050` | `gpu/virtio_gpu` + `gpu/framebuffer` |
| virtio-input | PCI `1AF4:1052` at slots 0x1c, 0x1d | `input/virtio_input` |
| virtio-blk | PCI `1AF4:1001`, `1AF4:1042` | `block/virtio_blk` (boot disk) |
| virtio-net | PCI class 0x02, vendor `1AF4` | `net/virtio_net` |
| virtio-rng | PCI `1AF4:1005`, `1AF4:1044` | `char/virtio_rng` |
| virtio-console | PCI `1AF4:1003`, `1AF4:1043` | `char/virtio_serial` |
| virtio-snd | PCI `1AF4:1059` | `sound/virtio_snd` |

### Console and Kernel Log

QEMU virt has one UART. The kernel drives the console UART the firmware's SPCR
names -- passed by the loader in `boot_info`, so it is right from the first
byte -- for its own early output (`platform_aarch64.c`) until the vt takes it
over; user-space console I/O is the
`pl011` driver's. The kernel log goes to the virtio console port
(`char/virtio_serial`), which the harness captures as `syslog.log`; x86_64's
`log.serial=com2` has no aarch64 counterpart.

### Diagnosis Doorbell

QEMU's `virt` machine has no NMI for its monitor to raise, so a diagnosis is
requested through a second PL011 the kernel owns: the harness adds it as the
second `-serial` (a socket chardev) at 0x09040000, INTID 40, and names it with
`debug.diag_doorbell=0x9040000,40` (doc 25). `aarch64_diag_doorbell_init`
(`diag_doorbell_aarch64.c`, from `irq_late_init`) maps the page through
`kernel_device_map`, checks the line is a valid SPI that is not an MSI frame's, checks
a PL011 answers there (its identification registers, read through a load whose
synchronous external abort `aarch64_exception` steps over, via
`aarch64_mmio_probe_fault` -- QEMU 8.2's `virt` maps nothing at 0x09040000),
claims both (`diag_doorbell_claim`), programs the UART for receive interrupts with no
FIFO, and configures the SPI through `gic_spi_configure_diag`: level-triggered,
routed to the boot CPU, Group 0 where the kernel owns the groups. The FIQ handler
(`aarch64_fiq`) alone touches the UART -- it drains the receive register,
clears the interrupt and ends it -- so no lock guards it. The byte's value is
ignored.

The DSDT lists the second UART as another `ARMH0011`, and acpi-bus publishes
it like the first. The kernel refuses a driver's grant of its page or line, so
device-manager logs `not driving the device of ...: it belongs to the kernel`
and leaves it alone; QEMU's DBG2 names only the console UART.

### Display and Input

The default display is a virtio GPU (`qemu_display` in `ARCHES`). Its GOP is
blit-only, so the loader allocates the scanout, the generic `framebuffer`
driver serves the text console on it, and `virtio_gpu` presents it, flushing
the damage the compositor and the text console report
([20-graphics-framebuffer-and-compositor.md](20-graphics-framebuffer-and-compositor.md),
"Display Presenter"). Runtime mode setting is ramfb's: a session that needs it
replaces the display with `QemuConfig.display_devices = ("-device", "ramfb")`.

Keyboard and mouse are virtio-input devices (`qemu_input` in `ARCHES`). Each
`virtio_input` instance registers `kbd` or `mouse` by what its device reports
and speaks the PS/2 drivers' protocols, translating evdev key codes to PS/2
Set 1 scancodes, so the vt and the compositor are unchanged
([15-drivers-and-services.md](15-drivers-and-services.md)).

### Clock and Power

The real-time clock is a Kconfig choice, "Real-time clock (aarch64)":
`WASMOS_RTC_PL031` (default) or `WASMOS_RTC_EFI`. Both are backends of the
shared rtc core (`src/drivers/rtc/core/`), as the x86_64 CMOS driver is; the
rule for the chosen one is appended by `RTC_RULES` in `scripts/system/BUILD.py`.
`halt` and `reboot` go through PSCI (`SYSTEM_OFF`, `SYSTEM_RESET`), over the
conduit the FADT's ARM boot flags declare (`platform_aarch64.c`), or the one the
firmware's entry level implies when the FADT declares none.

### Building and Testing

```sh
./configure out/aarch64_warp_smp configs/aarch64_warp_smp_defconfig
ninja -C out/aarch64_warp_smp run-qemu-test
```

Every QEMU battery runs on aarch64 under WARP (`aarch64_warp_smp` in
`tests/batteries.json`, four CPUs), in CI on an aarch64-linux runner under TCG. A test
whose subject aarch64 lacks -- ATA drives, the PS/2 controller, a second UART
-- is skipped there with `requires_arch` (`scripts/qemu_test_framework.py`),
whose reason names what is missing. The storage suites run on both: with no
IDE, the harness attaches the ESP, the `/user` image and the WFS image as
virtio-blk at pinned slots, and `storage_layout()` names those disks per
architecture, so the same partition, volume, WFS and driver-restart assertions
hold over ATA and over virtio-blk.

`WASMOS_QEMU_GIC_VERSION=2` (or `QemuConfig.gic_version = "2"`) boots a harness
session on a GICv2 instead of the GICv3 the machine entry in `ARCHES` names.

### Deferred Work

- Stopping a CPU that spins with IRQs masked where Group 0 is the secure
  world's (a GIC with two security states, or a GICv2's Non-secure view): the
  stop would need a pseudo-NMI (priority masking through the PMR).
- Containment of an uncorrected SError taken from EL0. The RAS syndrome
  decides whether the system continues (`aarch64_serror_classify`: a corrected
  error resumes, every other SError is fatal),
  but it does not name a culprit: the error is asynchronous, so the process
  current when it arrives need not be the one that caused it. Ending only that
  process needs error synchronization at exception entry (`aarch64_exception`
  TODO).
- virtio-gpu 3D (#284).
- A framebuffer for firmware without a GOP (x86_64's 0xCF8 scan has no
  counterpart; #399).
- PCI INTx routing from the host bridge's ACPI `_PRT`, which needs an AML
  interpreter; QEMU virt's fixed swizzle is used (`pci_cfg_aarch64.c`).
- CI coverage of the UEFI clock choice.
