## Boot Contract

> **Documentation status: Implemented reference.** The bootloader, the
> `boot_info_t` contract, and both architectures' entry paths described here ship.

This document describes the full boot handoff chain from UEFI to `kmain`:
the bootloader's responsibilities, the `boot_info_t` contract, the initfs
format, the kernel's two-stage entry sequence, and the memory layout
established before the scheduler starts.

---

### Bootloader Responsibilities

The bootloader is intentionally policy-light. It builds a trustworthy handoff
for the kernel and then gets out of the way. It must not start services, make
scheduling decisions, or embed OS policy.

Concrete responsibilities:
- Open the ESP via `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` and read `\kernel.elf`
  and `\initfs.img` into UEFI pool memory.
- Check the ELF magic and load all `PT_LOAD` segments at their stated
  physical addresses (`AllocatePages(EFI_ALLOCATE_ADDRESS, ...)`), including
  segments with misaligned `p_paddr` and zero-BSS (`p_memsz > p_filesz`)
  regions. Segments whose physical address is zero get `EFI_ALLOCATE_ANY_PAGES`.
  Executable segments are allocated as `EfiLoaderCode`, the others as
  `EfiLoaderData` (`src/boot/efi_elf_load.h`).
- Read the optional `\kernel.cmdline` (`read_kernel_cmdline`): at most 255 bytes,
  control characters become spaces. A missing file is not an error.
- Record the partition the image was loaded from, taken from the MEDIA/HARDDRIVE
  node of the boot device path (`capture_boot_partition`). A path without one is
  not an error.
- Validate the initfs blob against the `WMINITFS` magic, version, header size,
  entry size, and per-entry offset/size bounds before use.
- Locate and snapshot the ACPI RSDP pointer from the UEFI configuration table
  (ACPI 2.0 preferred; ACPI 1.0 as fallback), and the console UART the SPCR names.
- Capture framebuffer parameters before `ExitBootServices()` (see below).
- Snapshot the UEFI memory map and call `ExitBootServices()` with the correct
  `map_key`. Retry if `EFI_INVALID_PARAMETER` is returned (see below).
- Build a single contiguous `boot_info_t` blob and pass its pointer to the
  kernel entry point.
- Transfer control to the kernel ELF entry point (`e_entry`).

---

### UEFI Execution Sequence

Inside `efi_main`:

```
1.  HandleProtocol(image, EFI_LOADED_IMAGE_PROTOCOL_GUID)  → loaded image
    capture_boot_partition()                               → boot partition
2.  HandleProtocol(deviceHandle, EFI_SIMPLE_FILE_SYSTEM)   → volume FS
3.  fs->OpenVolume()                                       → root dir
4.  read_file_alloc(\kernel.elf)                           → kernel_buf
5.  read_file_alloc(\initfs.img)                           → initfs_buf
    read_kernel_cmdline(\kernel.cmdline)                   → cmdline (optional)
6.  initfs_valid(initfs_buf)                               → abort if invalid
7.  elf_is_valid(kernel_buf)                               → abort if invalid
8.  load PT_LOAD segments into physical addresses
9.  find_acpi_rsdp(system)                                 → rsdp, rsdp_length
10. capture_framebuffer_snapshot(system)                   → framebuffer_snapshot
11. ExitBootServices() retry loop (below), which fills the boot_info_t blob
12. (WASMOS_RTC_EFI only) hand the runtime services over (below)
13. jump to ehdr->e_entry(boot_info_t *)
```

Step 10 (framebuffer capture) happens before the `ExitBootServices()` loop
because GOP calls (`LocateProtocol`, `ConnectController`) can invalidate
`map_key` by mutating the UEFI memory map. Capturing the snapshot early keeps
the final `map_key` stable.

---

### Framebuffer Discovery

The bootloader uses a three-stage fallback strategy:

**Stage 1 — `LocateProtocol(GOP_GUID)`.**
The direct global GOP lookup. Succeeds on most OVMF/QEMU configurations.

**Stage 2 — `HandleProtocol(ConsoleOutHandle, GOP_GUID)` + `LocateHandleBuffer`.**
If `LocateProtocol` fails, try the console output handle directly. If that also
fails, enumerate all handles with GOP via `LocateHandleBuffer`, calling
`ConnectController` on each candidate before `HandleProtocol`.

**Stage 3 — PCI direct scan fallback (x86_64 only).**
If all UEFI GOP paths fail, scan PCI config space (bus 0–255, device 0–31,
function 0–7) for class-code `0x03` (display controller) and probe each MMIO
BAR (32-bit and 64-bit types) by writing `0xFFFFFFFF` and reading back the mask
to determine size. The largest candidate BAR is selected. Width, height, and
stride default to 1024×768×1024 when this path is taken.

Before the Stage 1 attempt, the bootloader calls `connect_graphics_controllers`
to connect, recursively, the console output handle, the standard error handle,
and every handle carrying `EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL`,
`EFI_PCI_IO_PROTOCOL` or `EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL`
(`src/boot/efi_connect.h`, GUIDs in `src/boot/uefi.h`). This binds GOP drivers on
firmware whose boot manager has not connected them. The passes are best-effort:
a protocol with no handles is skipped.

**Mode selection** (`gop_select_preferred_mode`) considers only the modes with a
32-bit RGB or BGR linear framebuffer, picks the one that is exactly
`WASMOS_DISPLAY_WIDTH` x `WASMOS_DISPLAY_HEIGHT` (1280x800 by default), and
otherwise the largest one that fits within that size.

**Pixel format encoding in `boot_info_t.flags`:**
Bits 11:8 carry the `EFI_GRAPHICS_PIXEL_FORMAT` value from the GOP mode info:

| Value | Meaning                          |
|-------|----------------------------------|
| 0     | RGB (8bpp per channel, reserved) |
| 1     | BGR (8bpp per channel, reserved) |
| 2     | PixelBitMask                     |
| 3     | BltOnly (no linear framebuffer)  |

The pixel format is packed as `(pixel_format & 0xF) << BOOT_INFO_FLAG_GOP_PIXEL_FORMAT_SHIFT`
(shift = 8). The PCI fallback path always writes `BOOT_INFO_FLAG_GOP_PRESENT`
with format bits zero (treated as RGB by convention).

**Blit-only GOP: the loader allocates the scanout.** A GOP whose mode is
`PixelBltOnly` (edk2's virtio-gpu driver) reports no linear framebuffer
(`FrameBufferBase` 0). Mode selection then considers the blit-only modes, and
the loader allocates a zeroed BGRX buffer as `EFI_LOADER_DATA`
(`gop_allocate_scanout`) and hands it over as the framebuffer, with format 1
(BGR). The kernel never reclaims loader data, so the scanout is kernel-owned:
it outlives the display driver that presents it and stays valid for the panic
writer. Nothing scans it out by itself; a display driver attaches its pages to
the device and flushes what is drawn
([20-graphics-framebuffer-and-compositor.md](20-graphics-framebuffer-and-compositor.md)).
The reservation covers the larger of the boot mode and 1600x900
(`GOP_SCANOUT_MAX_*`), so a display driver can change the mode without a new
buffer, and `framebuffer_size` reports the whole reservation.

---

### ACPI RSDP Discovery

The bootloader scans `EFI_SYSTEM_TABLE.ConfigurationTable` for two GUIDs:
- ACPI 2.0: `{8868e871-e4f1-11d3-bc22-0080c73c8881}`
- ACPI 1.0: `{eb9d2d30-2d88-11d3-9a16-0090273fc14d}`

ACPI 2.0 is preferred. On the first ACPI 2.0 match the search stops. ACPI 1.0
is accepted as a fallback if no 2.0 entry is found.

`rsdp_length` is set to 20 bytes for a revision below 2 (ACPI 1.0) or to the
descriptor's own length for revision ≥ 2 (ACPI 2.0 extended RSDP). For a
revision-2 length below 36 or over one page the loader uses the fixed 36 bytes
of the revision-2 structure (ACPI 6.5, 5.2.5.3). The kernel treats an
`rsdp_length` over one page (4096 bytes) as no RSDP and boots without ACPI: the
I/O APIC keeps its defaults (x86_64) and no ACPI tables are found (aarch64).
Consumers read the XSDT address only from an RSDP of revision 2 or higher and
at least 36 bytes.

### Console UART from the SPCR

While the firmware's identity map still covers its tables, the bootloader walks
the XSDT (the RSDT under ACPI 1.0) for the SPCR (`find_spcr_console`). When the
table gives its base address in system memory space, `console_uart_base` and
the SPCR interface type `console_uart_type` are recorded and
`BOOT_INFO_FLAG_CONSOLE_UART_PRESENT` is set (since `BOOT_INFO_VERSION` 8). The
kernel reads them before `serial_init` (`arch_platform_early_init`), so its
first byte goes to the UART the firmware names -- it cannot reach the ACPI
tables itself until the memory manager has built the physmap. aarch64 drives
a PL011 or an SBSA generic UART from it; x86_64's 16550s are at the legacy COM
ports and ignore it.

---

### ExitBootServices Retry Loop

UEFI requires that `ExitBootServices` is called with the `map_key` returned by
the most recent `GetMemoryMap` call. Any UEFI allocation between `GetMemoryMap`
and `ExitBootServices` — including pool allocations and `ConnectController`
calls — can increment the firmware's internal generation counter and invalidate
the key.

The bootloader handles this with a retry loop:

```
loop:
  GetMemoryMap(&mmap_size, mmap_buf, &map_key, ...)
    → if EFI_BUFFER_TOO_SMALL: free mmap_buf, allocate a larger one, retry
  fill boot_info_t (no UEFI allocations in this window)
  ExitBootServices(image, map_key)
    → if EFI_SUCCESS: done
    → if EFI_INVALID_PARAMETER: map_key stale, go back to loop
    → any other error: fatal
```

The framebuffer snapshot is captured before this loop so no GOP calls occur
inside it. The `boot_info_t` run (boot_info, map copy, initfs, module table) is
allocated on the first pass and reused while it is large enough; a map that
outgrows it replaces it with a larger run. Either buffer that is replaced is
freed first (`src/boot/efi_loader_alloc.h`), because anything still allocated as
`EFI_LOADER_DATA` at `ExitBootServices` stays reserved for the kernel's lifetime.
The last map buffer is the one exception: freeing it would invalidate the key.

### Runtime Services Handover (Kconfig `WASMOS_RTC_EFI`)

A loader built for the firmware clock (`-DWASMOS_EFI_RUNTIME`, aarch64 only)
calls `SetVirtualAddressMap` after `ExitBootServices`, on the firmware's
identity map, before entering the kernel (`efi_runtime_handover`,
`src/boot/boot.c`). Every `EFI_MEMORY_RUNTIME` region of `boot_info`'s own map
copy gets `VirtualStart = KERNEL_EFI_RUNTIME_VA + PhysicalStart`, in the
kernel's EFI runtime span (`0xFFFFFF9000000000`, 64 GiB, the aarch64
`vm_layout.h`; `src/boot/efi_runtime_map.h`). A region ending past
`KERNEL_EFI_RUNTIME_BYTES` leaves the services unhanded: no map call,
`BOOT_INFO_FLAG_EFI_RUNTIME_PRESENT` clear. On success `efi_runtime_services`
holds the table's kernel virtual address. Before the first call the kernel maps
every runtime region at its `VirtualStart` by type (`efi_rtc_init`,
`src/kernel/efi_rtc.c`): `EfiRuntimeServicesCode` read/write and executable,
`EfiMemoryMappedIO`/`EfiMemoryMappedIOPortSpace` Device-nGnRE, every other
runtime type read/write and never executable; a region named outside the span,
or one that cannot be mapped, leaves the clock unavailable. Runtime code is
writable because firmware without Memory Attributes Table splitting keeps each
runtime driver's `.data` and `.bss` inside its runtime-code allocation (UEFI
2.10, 4.6); the table, which would let the kernel map the code read-only and
the data non-executable, is not read (#1326). The call cannot be
undone, which is why only this configuration makes it.

---

### Boot Blob Memory Layout

All bootloader-provided data for the kernel lives in a single contiguous
allocation below 4 GiB, made with `AllocatePages(EFI_ALLOCATE_MAX_ADDRESS, ...)`
(`efi_loader_alloc.h`), so `entry.S`'s identity map of [0, 4 GiB) reaches it
before `paging_init`:

```
Offset 0:                   boot_info_t header           (sizeof(boot_info_t))
Offset sizeof(boot_info_t): UEFI memory map copy         (mmap_size bytes)
After memory map:           initfs.img copy              (initfs_size bytes)
After initfs copy:          boot_module_t table          (module_count × sizeof(boot_module_t))
```

`boot_info_t` pointers are set to offsets within this same allocation:
- `boot_info->memory_map` → start of the memory map copy
- `boot_info->initfs` → start of the initfs copy
- `boot_info->boot_config` → pointer into the initfs copy at the offset of the
  first `WASMOS_INITFS_ENTRY_CONFIG` entry's payload; the shipped initfs manifests
  (`scripts/initfs.{x86_64,aarch64}.toml`) carry none, so it is null
- `boot_info->modules` → start of the boot_module_t table

All pointers are physical addresses valid immediately after `ExitBootServices`.
After `paging_init` the kernel reaches them through the physmap
(`kernel_boot_build_bootinfo_shadow`).

---

### `boot_info_t` Contract

Current version: `BOOT_INFO_VERSION = 9` (`src/kernel/include/boot.h`). The table
lists every field in declaration order.

| Field                             | Type       | Meaning                                          |
|-----------------------------------|------------|--------------------------------------------------|
| `version`                         | `uint32_t` | `BOOT_INFO_VERSION`; kernel rejects mismatches   |
| `size`                            | `uint32_t` | `sizeof(boot_info_t)`; used for version checking |
| `flags`                           | `uint32_t` | see flag bits below                              |
| `memory_map`                      | `void *`   | pointer to UEFI memory descriptor array          |
| `memory_map_size`                 | `uint64_t` | total bytes in the map array                     |
| `memory_desc_size`                | `uint64_t` | size of one `EFI_MEMORY_DESCRIPTOR`              |
| `memory_desc_version`             | `uint32_t` | descriptor struct version from UEFI              |
| `framebuffer_base`                | `void *`   | linear framebuffer physical base address         |
| `framebuffer_size`                | `uint64_t` | framebuffer byte length                          |
| `framebuffer_width`               | `uint32_t` | horizontal resolution in pixels                  |
| `framebuffer_height`              | `uint32_t` | vertical resolution in pixels                    |
| `framebuffer_pixels_per_scanline` | `uint32_t` | scanline stride in pixels                        |
| `modules`                         | `void *`   | pointer to `boot_module_t` array                 |
| `module_count`                    | `uint32_t` | number of entries in the module array            |
| `module_entry_size`               | `uint32_t` | `sizeof(boot_module_t)` for forward compat       |
| `rsdp`                            | `void *`   | ACPI RSDP physical pointer (null if not found)   |
| `rsdp_length`                     | `uint32_t` | 20 for ACPI 1.0; full length for ACPI 2.0        |
| `initfs`                          | `void *`   | pointer to initfs blob copy                      |
| `initfs_size`                     | `uint32_t` | initfs blob byte length                          |
| `boot_config`                     | `void *`   | pointer to boot config payload (within initfs)   |
| `boot_config_size`                | `uint32_t` | boot config payload byte length                  |
| `boot_partition_start`            | `uint64_t` | first LBA of the partition booted from           |
| `boot_partition_size`             | `uint64_t` | its size in blocks                               |
| `boot_partition_signature`        | `uint8_t[16]` | GPT partition GUID or MBR signature           |
| `boot_partition_number`           | `uint32_t` | partition number                                 |
| `boot_partition_signature_type`   | `uint8_t`  | 0 none, 1 MBR, 2 GPT                             |
| `boot_partition_reserved`         | `uint8_t[3]` | padding                                        |
| `cmdline`                         | `char[256]` | `\kernel.cmdline`, sanitized, NUL-terminated (`BOOT_CMDLINE_MAX`) |
| `efi_runtime_services`            | `uint64_t` | runtime services table, KERNEL VIRTUAL address in the EFI runtime span (since 9) |
| `console_uart_base`               | `uint64_t` | physical base of the SPCR's console UART         |
| `console_uart_type`               | `uint32_t` | SPCR interface type (below)                      |
| `console_uart_reserved`           | `uint32_t` | zero                                             |

`console_uart_type` values: `BOOT_CONSOLE_UART_16550` `0x00`,
`BOOT_CONSOLE_UART_PL011` `0x03`, `BOOT_CONSOLE_UART_SBSA_32BIT` `0x0D`, and
`BOOT_CONSOLE_UART_SBSA` `0x0E`.

**Flag bits:**

| Bit / field                              | Meaning                                  |
|------------------------------------------|------------------------------------------|
| `BOOT_INFO_FLAG_GOP_PRESENT` (bit 0)     | framebuffer fields are valid             |
| `BOOT_INFO_FLAG_MODULES_PRESENT` (bit 1) | modules array is valid                   |
| `BOOT_INFO_FLAG_INITFS_PRESENT` (bit 2)  | initfs pointer and size are valid        |
| `BOOT_INFO_FLAG_BOOT_PARTITION_PRESENT` (bit 3) | `boot_partition_*` are valid      |
| `BOOT_INFO_FLAG_CMDLINE_PRESENT` (bit 4) | `cmdline` holds the ESP's command line   |
| `BOOT_INFO_FLAG_EFI_RUNTIME_PRESENT` (bit 5) | `efi_runtime_services` is valid      |
| `BOOT_INFO_FLAG_CONSOLE_UART_PRESENT` (bit 6) | `console_uart_*` are valid          |
| bits 11:8                                | `EFI_GRAPHICS_PIXEL_FORMAT` (4 bits)     |

**Rules:**
- `boot_info_t` is append-only and versioned. New fields go at the end.
- The kernel validates `version` and `size` before accessing any other field. A
  different `version`, or a `size` below its own `sizeof(boot_info_t)`, panics
  (`invalid_boot_info`).
- Callers must check individual flag bits before dereferencing the corresponding
  pointer fields.

---

### `boot_module_t` Contract

Each WASMOS-APP entry in the initfs generates one `boot_module_t` record:

| Field      | Type        | Meaning                                               |
|------------|-------------|-------------------------------------------------------|
| `base`     | `uint64_t`  | physical address of the payload (within initfs copy)  |
| `size`     | `uint64_t`  | payload byte length                                   |
| `type`     | `uint32_t`  | `BOOT_MODULE_TYPE_WASMOS_APP = 1` (`_NONE = 0`)       |
| `reserved` | `uint32_t`  | zero                                                  |
| `name`     | `char[48]`  | NUL-terminated copy of `wasmos_initfs_entry_t.path`, cut at 47 characters |

Modules are ordered by their position in the initfs entry table.
Module indices in the kernel match initfs entry position (first WASMOS-APP
entry = module 0, etc.).

---

### Initfs Format

The bootstrap image format is minimal and append-only.

The initfs carries what must run before `/wasmos` is mounted -- the boot
chain, the bus services, the drivers and filesystems that mount `/boot` and
`/wasmos`, the device-manager rules -- and boot-time test fixtures
(`scripts/initfs.<arch>.toml`). `sysinit` and every service `sysinit.rc`
starts live on the system volume: `init` spawns sysinit by path once `/wasmos`
is mounted (`INIT_SYSINIT_PATH`, `src/kernel/kernel_init_runtime.c`), so a new
service is installed on the system volume, not added to the initfs.

**Header (`wasmos_initfs_header_t`, packed):**

| Field         | Type       | Value / meaning                          |
|---------------|------------|------------------------------------------|
| `magic`       | `char[8]`  | `"WMINITFS"` (no null terminator)        |
| `version`     | `uint16_t` | `WASMOS_INITFS_VERSION = 1`              |
| `header_size` | `uint16_t` | `sizeof(wasmos_initfs_header_t)` = 28    |
| `entry_count` | `uint32_t` | number of entries                        |
| `entry_size`  | `uint32_t` | `sizeof(wasmos_initfs_entry_t)` = 112    |
| `total_size`  | `uint32_t` | total blob size in bytes                 |
| `reserved`    | `uint32_t` | zero                                     |

**Entry table (`wasmos_initfs_entry_t`, packed, one per entry):**

| Field    | Type       | Meaning                                                     |
|----------|------------|-------------------------------------------------------------|
| `type`   | `uint32_t` | see entry types below                                       |
| `flags`  | `uint32_t` | reserved: no bit is defined; written as zero, never read    |
| `offset` | `uint32_t` | byte offset of payload from start of blob                   |
| `size`   | `uint32_t` | payload byte length                                         |
| `path`   | `char[96]` | NUL-terminated logical path (e.g. `system/drivers/ata.wap`) |

Entry table immediately follows the header. Payload data is packed after the
entry table.

**Entry types:**

| Value | Name                             | Meaning                    |
|-------|----------------------------------|----------------------------|
| 0     | `WASMOS_INITFS_ENTRY_NONE`       | unused/padding             |
| 1     | `WASMOS_INITFS_ENTRY_WASMOS_APP` | WASMOS-APP package payload |
| 2     | `WASMOS_INITFS_ENTRY_CONFIG`     | boot config binary blob (no shipped manifest has one) |
| 3     | `WASMOS_INITFS_ENTRY_DATA`       | generic data payload       |

**Bootloader validation checks** (fail-fast, abort if any fails):
1. blob size ≥ `sizeof(wasmos_initfs_header_t)`
2. `magic == "WMINITFS"`
3. `version == WASMOS_INITFS_VERSION`
4. `header_size == sizeof(wasmos_initfs_header_t)`
5. `entry_size == sizeof(wasmos_initfs_entry_t)`
6. `total_size ≤ loaded file size`
7. header plus entry table ≤ `total_size`
8. for each entry: `entry->offset + entry->size ≤ total_size`
9. for each entry: `entry->offset ≥ header_size + entry_count * entry_size`
   (payload data cannot overlap the header or entry table)

---

### Kernel Memory Layout

This section and the next describe x86_64; aarch64's entry and layout follow
them (*aarch64 Entry*) and in
[38-aarch64-platform.md](38-aarch64-platform.md).

The kernel ELF has two load groups with different physical and virtual addresses.

**Group 1 — bootstrap (loaded at low physical addresses):**

```
VMA == LMA == 0x100000  (KERNEL_LOAD_BASE)
  .bootstrap.text  (.start.low)       — _start and page-table fill routines
  .bootstrap.data  (.start.low.data)  — bootstrap_boot_info slot (unreferenced)
  .bootstrap.bss   (.start.low.bss)   — bootstrap page tables (8 × 4 KiB)
```

Bootstrap sections occupy from `0x100000` to `__bootstrap_end`, rounded up to
the next 2 MiB boundary for `__kernel_lma`.

**Group 2 — kernel proper (higher-half virtual, low physical):**

```
VMA == 0xFFFFFFFF80000000 + __kernel_lma  (KERNEL_HIGHER_HALF_BASE + __kernel_lma)
LMA == __kernel_lma

  .text     — kernel code
  .rodata   — read-only data (4 KiB aligned)
  .data     — initialized data (4 KiB aligned)
  .bss      — zero-initialized data (4 KiB aligned)
  __stack_top  — 64 KiB stack area above .bss
```

The invariant is `vaddr - KERNEL_HIGHER_HALF_BASE == lma` for all higher-half
sections. This means the bootstrap large-page mapping at
`PML4[511][510][0..31]` (64 MiB, 2 MiB pages starting at physical 0) resolves
the same bytes as the ELF `PT_LOAD` population at `p_paddr == lma`.

The stack area is an address range the linker script reserves, not a section: it
is not part of `.bss` and is not zeroed.

---

### Kernel Entry and Bootstrap

`BOOTX64.EFI` calls `kernel_entry(boot_info)` via the Microsoft x64 UEFI
calling convention, which places the first argument in `RCX`. The ELF entry
point is `_start` in `.start.low`.

**Stage 1: `_start` (physical address ~0x100000, on the firmware's page tables)**

1. Move `RCX` (`boot_info_t *`) into `R15`, which carries it to `_start_high`.
2. Zero-fill the three page-table root pages:
   `bootstrap_pml4`, `bootstrap_pdpt_low`, `bootstrap_pdpt_high`.
3. Fill four 2 MiB-page PDs (`bootstrap_pd0`–`pd3`) for the identity map
   covering physical 0–4 GiB (low slot, PML4[0]).
4. Fill one 32-entry 2 MiB-page PD (`bootstrap_pd_high`) covering physical
   0–64 MiB (higher-half slot, PML4[511][510]).
5. Wire up PML4 → PDPT → PD for both slots.
6. Load `bootstrap_pml4` into `CR3`.
7. Jump to `_start_high` via `movabs` + indirect jump (required because the
   target VMA is above 4 GiB).

**Stage 2: `_start_high` (VMA 0xFFFFFFFF80000000+, paging active)**

1. Set `RSP` to `__stack_top` (higher-half virtual address).
2. Zero the `.bss` region (`__bss_start` to `__bss_end`).
3. Move the `boot_info_t *` from `R15` into `RDI` (System V x86_64 first argument
   register). It is a physical address, read through the identity map.
4. Call `kmain(boot_info_t *)`.

`paging_init`, called from `mm_init`, replaces these tables with the permanent
kernel root: the kernel image alone at the same base, mapped by section
(`.text` read-only and executable, `.rodata` read-only, `.data`/`.bss`
read/write and never executable), and the physmap at `0xFFFFFF0000000000`
([06-memory-management.md](06-memory-management.md), Address Space Layout).
The kernel root keeps an identity map of the first 1 GiB; new user roots start
with an empty low slot.

**Bootstrap page table layout:**

```
PML4[0]   → bootstrap_pdpt_low
  [0..3]  → bootstrap_pd0..pd3  (identity 0–4 GiB, 2 MiB pages, P+W)

PML4[511] → bootstrap_pdpt_high
  [510]   → bootstrap_pd_high   (maps physical 0–64 MiB to VMA 0xFFFFFFFF80000000)
```

The 64 MiB bootstrap window (`KERNEL_BOOTSTRAP_WINDOW_BYTES`) covers the kernel `.text`, `.rodata`, `.data`,
`.bss`, and initial stack regardless of how large the kernel binary grows up to
that limit.

### aarch64 Entry

`BOOTAA64.EFI` calls `kernel_entry(boot_info)` with AAPCS64, the target's only
calling convention, so `boot_info_t *` arrives in `x0`
(`src/boot/boot.c`). Before the jump the loader cleans every loaded segment to
the point of coherency and invalidates the instruction cache, and with
`WASMOS_EFI_RUNTIME` it calls `SetVirtualAddressMap` so UEFI runtime services
are callable in the kernel's EFI runtime span (Runtime Services Handover,
above).

`_start` (`src/kernel/arch/aarch64/entry.S`, run at its physical address):

1. Masks every exception class and records the exception level it was entered at
   (`aarch64_boot_el`).
2. Entered at EL2, turns the EL2 MMU off, makes EL1 AArch64 with the timer
   and FP/SIMD untrapped, and drops to EL1h (EL3 entry is not supported);
   entered at EL1, turns the firmware's MMU and caches off.
3. Enables FP/SIMD at EL1 (`CPACR_EL1.FPEN`), since kernel code uses it.
4. Builds one level-1 table mapping physical [0, 4 GiB) as 1 GiB blocks -- the
   first Device-nGnRE (QEMU virt's devices), the rest Normal write-back -- and
   hangs it below two level-0 tables: TTBR0 slot 0 (the identity map) and
   TTBR1 slot 511 (the bootstrap window at `0xFFFFFF8000000000`, which
   `paging_init` replaces with a mapping of the kernel image alone).
5. Turns the MMU and caches on and jumps to `_start_high` at its linked
   higher-half address.

`_start_high` installs the exception vectors, switches to the kernel stack,
zeroes `.bss` and calls `kmain(boot_info)`. The identity map stays installed as
the boot-time physical alias, as on x86_64.

---

### Boot Flow

1. UEFI loads `BOOTX64.EFI` (`BOOTAA64.EFI` on aarch64).
2. Bootloader loads `kernel.elf` and `initfs.img` from the ESP root.
3. Bootloader validates the ELF header, loads all `PT_LOAD` segments, validates
   the initfs, locates ACPI RSDP, captures the framebuffer snapshot.
4. Bootloader fills `boot_info_t` and exits boot services.
5. `_start` builds bootstrap page tables and jumps to `_start_high`.
6. `_start_high` clears `.bss` and calls `kmain(boot_info_t *)`.
7. `kmain` initializes core subsystems and spawns the kernel `init` task.
8. `init` starts the process manager and then `supervisor` from the boot modules.
9. `supervisor` starts `fs-manager`, `fs-tmpfs`, `fs-init`, and `device-manager`
   from the boot modules as critical units.
10. `device-manager` starts `pci-bus` and `acpi-bus` and applies the initfs rules to
    what they report: the boot disk's driver (`ata` on x86_64, `virtio_blk` on
    aarch64), `partition_manager`, `volume_manager`, and `fs_fat` for the boot
    volume, which is mounted at `/boot`, and `fs_wfs` for the system volume
    `kernel.cmdline` names (`system.volume=<uuid>`), which is mounted at
    `/wasmos` (doc 42).
11. `init` waits for the `/wasmos` mount (`FSMGR_IPC_MOUNT_WAIT_REQ`, at most
    60 s; then it logs the uuid it looked for and panics with
    `init_no_system_mount`) and spawns `/wasmos/system/services/sysinit.wap`.
12. `sysinit` interprets the `sysinit.rc` script, which starts the remaining
    services and submits the supervised ones to `supervisor`.

A console UART stub (`arch_console_uart_*`) -- COM1 (`0x3F8`) on x86_64, the UART
the SPCR names on aarch64 -- is active from early in `kmain` through all
of the above, providing diagnostic output before any driver is online.

---

### Boot Ownership

| Component     | Owns                                                             |
|---------------|------------------------------------------------------------------|
| `BOOTX64.EFI` / `BOOTAA64.EFI` | UEFI interaction, file I/O, memory map, blob construction |
| `_start`      | bootstrap page tables, CR3 load (aarch64: EL drop, TTBR0/TTBR1, MMU on) |
| `_start_high` | BSS clear, stack setup, `kmain` call                             |
| `kmain`       | core subsystem init, permanent page tables, `init` task spawn    |
| `init`        | system bootstrap sequencing (process manager → `supervisor` → `/wasmos` → `sysinit`) |
| `supervisor`  | the critical boot units and restart of supervised services       |
| `device-manager` | bus enumeration, driver and mount startup from rules          |
| `sysinit`     | service startup from the `sysinit.rc` script                     |

`sysinit` is intentionally narrow. It runs the directives of `sysinit.rc`
(`start`, `spawn`, `exec`, `wait-svc`, `service`) in order. It is not a second
bootstrap coordinator and does not make device or mount policy decisions.

---

### Invariants

1. **The bootloader sets no OS policy.** It loads files, fills `boot_info_t`,
   and transfers control. No service startup, no scheduling decisions.
2. **`boot_info_t` is validated before use.** The kernel checks `version` and
   `size` before accessing any field. Flag bits are checked before
   dereferencing pointer fields.
3. **`boot_info_t` is append-only.** New fields go at the end. Fields are never
   removed or reordered. The `size` field allows future callers to detect older
   structs.
4. **Initfs is validated before use.** The bootloader aborts on any validation
   failure rather than passing a potentially corrupt blob to the kernel.
5. **Bootstrap page tables cover both identity and higher-half windows.**
   The identity map (0–4 GiB) keeps `_start` execution coherent during the
   transition; the higher-half bootstrap window (64 MiB at
   `0xFFFFFFFF80000000` on x86_64, 4 GiB at `0xFFFFFF8000000000` on aarch64)
   covers the kernel image and the frame allocator's boot tables until
   `paging_init` maps the image alone at the same base.
6. **No UEFI calls between the final `GetMemoryMap` and `ExitBootServices`.**
   The bootloader builds the `boot_info_t` blob (no allocation) in this window
   to keep `map_key` stable.
