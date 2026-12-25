## Ring3 Isolation and Kernel/User Separation

> **Documentation status: Mixed reference and proposal.** Everything here ships
> except "Deferred Hardening", which describes work that is not built, and the
> move of the existing native services to ring 3 that "Native Service
> Isolation" names as open.

This document describes the x86_64 privilege separation model, memory isolation
enforcement, syscall interface, user-origin fault containment, capability system,
IPC authentication, and the ring3 validation gates. "Ring 3" names the
unprivileged level on both architectures: on aarch64 it is EL0, entered and left
through `ERET` and the exception vectors, with the user root in TTBR0 and the
kernel half in the shared TTBR1; syscalls are `svc #0` (number in `x8`), and
native ring-3 images link with `arch/aarch64/ring3_native.ld`. User-root
verification, kernel access to user memory and capabilities are arch-neutral, and
`run-qemu-ring3-threading-test` passes on both architectures
([38-aarch64-platform.md](38-aarch64-platform.md)). Fault containment matches
x86_64's: every synchronous exception taken from EL0 that is neither an SVC nor
an abort `mm_handle_page_fault` resolves -- an undefined instruction, `BRK`, a PC
alignment fault, an unresolved abort -- terminates only the process, with exit
status -11 and `PROC_EXIT_REASON_FAULTED` (`aarch64_exception`). The boot
option `debug.el0_fault_test=all` raises each provokable class from EL0
(`tests/test_el0_faults.py`). An SError taken from EL0 is asynchronous and is
not contained: it still panics the kernel (#283).

---

### Threat Model

The baseline threat is a compromised or malformed user-space process (WASM or
native payload) that:
- crashes or hangs the kernel
- reads/writes/executes kernel memory
- spoofs privileged IPC or control-plane operations
- abuses transfer-buffer grants for cross-process access

The target property is containment: the offending process is terminated; the
kernel and all other processes continue.

---

### Virtual Address Layout

| Range                                                               | Owner  | Notes                                            |
|---------------------------------------------------------------------|--------|--------------------------------------------------|
| `0x0000000000000000–0x0000007FFFFFFFFF`                             | none   | Below user range; pml4[0] stripped in user roots |
| `0x0000008000000000–0x000000FFFFFFFFFF` (`USER_VA_MIN` up to, excluding, `USER_VA_MAX`) | user | pml4[1] (`USER_PML4_INDEX=1`)          |
| `0x0000008100000000+` (`MM_USER_STACK_BASE`)                        | user   | User stack allocation base                       |
| `0x0000008700000000–0x00000087FFFFFFFF` (`MM_USER_NATIVE_STACK_BASE`) | user | Ring-3 native image main-thread stacks; the window's first page is never given out |
| `0x0000008800000000–0x00000088FFFFFFFF` (`MM_USER_IMAGE_BASE`)      | user   | Ring-3 native image segments, at their link addresses |
| pml4[256–509]                                                       | kernel | Linear-memory slot window, supervisor-only       |
| pml4[510]                                                           | kernel | Physmap, supervisor-only                         |
| `0xFFFFFFFF80000000+` (`KERNEL_HIGHER_HALF_BASE`)                   | kernel | pml4[511], kernel text/data/heap                 |

Sources: `src/kernel/arch/x86_64/paging.c` (`USER_PML4_INDEX=1`),
`src/kernel/arch/x86_64/cpu_x86_64.c` (`USER_VA_MIN/MAX`),
`src/kernel/memory.c` (`MM_USER_STACK_BASE`),
`src/kernel/include/memory.h` (`MM_USER_NATIVE_STACK_BASE`, `MM_USER_IMAGE_BASE`),
`src/kernel/include/paging.h` (`KERNEL_HIGHER_HALF_BASE`).

---

### GDT and Segment Selectors

Source: `src/kernel/arch/x86_64/cpu_x86_64.c`

Each CPU has its own GDT and TSS (`cpu->arch.gdt`, `cpu->arch.tss`), built from
`k_gdt_template`. The GDT has 7 entries:

| Index | Selector | Use                     |
|-------|----------|-------------------------|
| 0     | 0x00     | Null                    |
| 1     | 0x08     | Kernel CS               |
| 2     | 0x10     | Kernel DS               |
| 3     | 0x18     | User CS base            |
| 4     | 0x20     | User DS base            |
| 5–6   | 0x28     | TSS (64-bit, two slots) |

At ring3 entry the CPU uses `0x1B` (0x18 | RPL=3) as CS and `0x23` (0x20 | RPL=3)
as DS/SS. `(cs & 0x3u) == 0x3u` is the kernel's user-mode origin check.

#### TSS and Interrupt Stacks

- `g_bsp_rsp0_stack`: 16 KiB (`CPU_IST_STACK_SIZE = 16384u`) — the BSP's RSP0 for
  general privilege-level changes at interrupt/trap entry. APs use
  `g_ap_rsp0_stacks` (`smp.c`)
- `g_irq0_ist_stack`: 16 KiB, pre-filled with `0xCC`, guarded by canary at
  bottom — the BSP's IST1, used only by the timer (IRQ 0) gate. APs use
  `g_ap_ist_stacks` (`smp.c`), which carry no canary
- `cpu_set_kernel_stack(rsp0)` updates the running CPU's TSS `rsp0` on context
  switch

---

### User Entry Setup

`process_set_user_entry(pid, rip, user_rsp)` in `src/kernel/process.c`:

1. Refuses a zero `rip` or `user_rsp`, and a process whose kernel stack lies
   below `KERNEL_SHARED_VA_MIN`
2. `paging_strip_low_slot_in_root(user_root)` — removes the low slot (pml4[0])
   from the process's page-table root
3. `paging_verify_user_root_no_low_slot(user_root, 1)` — verifies the strip
   succeeded and no unexpected kernel mappings are present in the user root
4. `arch_context_set_user_entry` sets `rip`, `cs = USER_CS_SELECTOR` (0x1B),
   `ss = USER_DS_SELECTOR` (0x23), `rflags = 0x200` (IF=1, all else clear), and
   `user_rsp`
5. Copies `ctx` to the main thread; the thread's `root_table` is set to the
   process's verified user root

Ring3 code runs at CPL=3 with an address space that has pml4[0]=0, pml4[1]=user
mappings, and the kernel entries of the table above (accessible only from CPL=0
since kernel page tables do not carry `PT_FLAG_USER`).

A thread already running in the kernel leaves for user mode one way through
`process_enter_user(pc, sp, arg0)` (`src/kernel/process.c`): it strips and
verifies the low slot of the process's context root as steps 2 and 3 above do,
drains the preempt-guard depth to 0, records that root as the thread's and makes
it current, marks the process user mode, installs the thread's entry stack, and
calls `arch_user_enter` (`src/kernel/include/arch/user_enter.h`). That function,
shared by every kernel whatever its WASM runtime, is the single transition into
CPL 3 / EL0 with a given register set: x86_64 builds an `iretq` frame
(`USER_CS_SELECTOR`, `USER_DS_SELECTOR`, RFLAGS 0x202) with every other general
and vector register zeroed; aarch64 sets `SP_EL0`, `ELR_EL1` and `SPSR_EL1 = 0`
and `eret`s. WARP's ring-3 call (`arch_warp_r3_enter`) leaves through
`arch_user_enter_regs` as well, with the return trampoline in the link slot.

Every path above sets `process_t.user_mode`, which `/sys/proc/<pid>/ring`
reports ([Sysfs](40-sysfs.md)): `process_set_user_entry`,
`process_thread_spawn_user_internal`, `process_enter_user` and
`warp_r3_call_export`. The bit is never cleared while the process lives.

#### Which Workloads Reach Ring 3

Ring 3 is not a global mode; it is entered per workload, by one of four paths.
Everything else executes at CPL=0.

| workload | ring | entry path |
|---|---|---|
| WARP guest code, a module's start function included | 3 | `warp_r3_call_wrapper` (`src/kernel/warp_driver.cpp`; the start function first, `warp_r3_take_start`, then each export, `warp_r3_call_export`) → `arch_warp_r3_enter` → `WARP_R3_ENTRY_TRAMPOLINE`; host calls re-enter the kernel via `int 0x80` (x86_64) or `svc #0` (aarch64) with number `WARP_HC_SYSCALL_BASE` (0x100) + ordinal |
| the start function of a library `dlopen` links under WARP | 0 | `warp_driver_start_module` inside the `dl_load` host call, which a ring-3 call cannot nest in; the stack check is off there (#841) |
| native ring-3 probes | 3 | `process_set_user_entry` (`src/kernel/process.c`), called only from `kernel_ring3_smoke_runtime.c` and `kernel_ring3_probe_runtime.c` |
| native ring-3 threads | 3 | `process_thread_spawn_user_internal` (`src/kernel/process.c`), called only from the `THREAD_CREATE` case in `syscall.c` |
| native `.wap` images tagged with `WASMOS_NATIVE_SYSCALL_ABI_TAG` (font-service, gfx-compositor, the GPU drivers framebuffer, bochs and ramfb, the test probe) | 3 | `native_driver_load_ring3` at start, then `native_driver_enter_ring3` → `process_enter_user` from the native subsystem's entry call (`src/kernel/wasmos_app.c`); see *Native Service Isolation* |
| **the wasm3 interpreter** — the only runtime executing guest code at CPL=0, besides the `dlopen` row above | **0** | `process_trampoline` → `entry_fn(...)` (`src/kernel/process.c`) — no ring transition occurs |
| untagged native `.wap` images (net-stack, and `examples/r0probe.wap`, the test probe built for ring 0) | 0 | `native_driver_start` calls the entry on the process's kernel thread; see *Native Service Isolation* |

`src/kernel/wasm3/` contains no ring-3 code. The interpreter loop executing a guest is
ordinary kernel code on the process's kernel thread.

A GUEST MODULE HAS NO CPL OF ITS OWN. It is bytecode, never native instructions,
so the privilege level in effect while its semantics execute is the
interpreter's. The ring-0 row above names the interpreter, not the application:
a wasm3 process owns a context and user-VA mappings exactly as a WARP one does,
and nothing about its address space may be inferred from this row. Reading the
row as "a wasm3 app is a ring-0 app" is the specific error this section exists to
prevent.

Two consequences follow, and both are load-bearing:

- **A wasm3 guest is never timer-preempted**, because the frame the timer
  interrupts belongs to the interpreter and is kernel-mode. `process_preempt_from_irq`
  (`src/kernel/process.c`) returns 0 for a frame whose origin is
  `ARCH_IRQ_FRAME_KERNEL`, whatever `preempt_is_enabled()` answers. A
  guest loop that makes no host call therefore holds its CPU until it returns.
  No preemption level is held for it; the privilege level alone makes it
  non-preemptible.
- **A WARP guest is preempted normally**, because it is interrupted at CPL=3.

The wasm3 subsystem additionally holds a per-process `runtime_lock` across the
whole timeslice (`process_trampoline` in `src/kernel/process.c`; set by
`needs_runtime_lock` in `src/kernel/wasmos_app.c`), serialising re-entry into one runtime.

#### A WARP Guest Runs Against the Active Root, Not the Context Root

`mm_context_root_table(proc->context_id)` is **not** the table a WARP guest
executes against. Guest windows are published into
`paging_get_current_root_table()` by `warp_ring3_sync_linmem_user_window` and
`warp_mem_ring3_map_linmem` (`src/kernel/warp/link.cpp`), so the two roots differ
for the lifetime of the process. Measured on a booted CLI via `kmaps`:

| root | PML4[0] (low slot) | PML4[1] (`USER_VA_MIN`) |
|---|---|---|
| context root `0x2c31000` | present | empty |
| active root `0x2cd8000` | 0 | present, USER |

The low-slot invariant belongs to the **active** root. The context root keeps its
low slot legitimately, because no ring-3 code runs against it; verifying that root
under WARP reports a failure on every healthy boot. `wasmos_kmap_dump` verifies
accordingly: the WARP backend checks the active root, the wasm3 backend checks the
context root gated on a ring-3 caller — which is correct there, because the two
ring-3 paths wasm3 can see (`process_set_user_entry`, the native user-thread
spawn) do run against the context root and strip the slot in it. The two gates are
not interchangeable.

`kmap_dump_all` verifies nothing under WARP: another process's active root is the
CR3 of whichever CPU is running it, which the caller cannot observe.

#### Low-Slot Policy

`IDENTITY_PD_COUNT = 0` in `src/kernel/arch/x86_64/paging.c`. New user roots are created
with pml4[0]=0. Process spawn then gives a context root a private deep copy of the
kernel root's low slot (`paging_clone_low_slot_in_root`), and
`process_set_user_entry` strips that copy before the process goes to ring3. The
kernel root itself keeps its bootstrap low slot.

---

### Page Table Flag Model

Source: `src/kernel/arch/x86_64/paging.c`, `src/kernel/arch/x86_64/cpu_x86_64.c`

| Flag              | Bit    | Meaning                             |
|-------------------|--------|-------------------------------------|
| `PT_FLAG_PRESENT` | bit 0  | Page is mapped                      |
| `PT_FLAG_WRITE`   | bit 1  | Writable                            |
| `PT_FLAG_USER`    | bit 2  | Accessible at CPL=3                 |
| `PT_FLAG_NX`      | bit 63 | Execute-disable (requires EFER.NXE) |

NX (`IA32_EFER_NXE = 1<<11`) is enabled at boot. User mappings that require
`MEM_REGION_FLAG_USER` must be explicitly flagged; the page-map path rejects
user-slot addresses without `MEM_REGION_FLAG_USER` and kernel-slot addresses
with it.

#### Memory Region Flags

Source: `src/kernel/include/memory.h`

| Flag                    | Value | Meaning                            |
|-------------------------|-------|------------------------------------|
| `MEM_REGION_FLAG_READ`  | 1<<0  | Readable                           |
| `MEM_REGION_FLAG_WRITE` | 1<<1  | Writable                           |
| `MEM_REGION_FLAG_EXEC`  | 1<<2  | Executable                         |
| `MEM_REGION_FLAG_USER`  | 1<<3  | Must be in user VA range (pml4[1]) |
| `MEM_REGION_FLAG_DEVICE` | 1<<4 | Device memory                      |
| `MEM_REGION_FLAG_PHYS_EXTERNAL` | 1<<31 | Backing frames are not the context's to free |

---

### Syscall Interface

Source: `src/kernel/include/syscall.h`, `src/kernel/syscall.c`

On x86_64 syscalls use `INT 0x80` (vector `X86_VECTOR_SYSCALL = 0x80`). RAX
holds the syscall number; up to six arguments are in RDI, RSI, RDX, RCX, R8, R9
(the x86-64 SysV order, `arch_syscall_arg`). The return value is in RAX, and a
second result, where a call has one, in RDX. On
aarch64 they use `svc #0` with the number in `x8`, arguments in `x0..x5` and
results in `x0`/`x1` ([09-process-and-ipc.md](09-process-and-ipc.md)).

The calls are declared in `abi/syscalls.yaml`, the single definition of their
numbers, parameters, results and per-call contract
([34-abi-idl-and-error-model.md](34-abi-idl-and-error-model.md)). The reference
table generated from it is
[`abi/generated/docs/syscalls.md`](../../abi/generated/docs/syscalls.md).
Numbers are explicit, append-only and below `0x100`:

| Numbers     | Calls                                                              |
|-------------|--------------------------------------------------------------------|
| 0–15, 18    | process, thread, mutex and IPC primitives (`NOP` … `EXIT_REASON`); hand-written cases in `src/kernel/syscall.c` |
| 16–17       | `WARP_RETURN`, `WARP_MEMORY_HELPER`: the ring-3 WARP trampolines, WARP kernels only |
| 19–55       | the native driver API ([Native System Calls](#native-system-calls)); generated dispatch, bodies in `src/kernel/syscall_native.c` |
| 0x100–0x1FF | WARP host calls: `WARP_HC_SYSCALL_BASE` + host-call ordinal        |

#### Return Values

RAX (x0) is 0 or a non-negative success value (a pid, a tid,
`USER_MUTEX_BUSY`), or a negative code from `abi/errors.yaml`
([34-abi-idl-and-error-model.md](34-abi-idl-and-error-model.md)),
sign-extended to 64 bits; a tid is zero-extended, so read as `int64_t` a
success is never negative. A value that spans the full 32-bit range travels
in RDX (x1). The calls that define that register declare it as `result2:` in
`abi/syscalls.yaml`: `THREAD_JOIN` (the joined thread's exit status), `WAIT`
(the reaped child's exit status), `IPC_CALL` (the reply's `arg0`), and the
native driver API calls that return a value beside their status (`IO_IN8`,
`IO_IN16`, `IO_REGION_READ`, `IPC_ENDPOINT_OWNER`, `IPC_SELECT_LISTEN`,
`IPC_SELECT_WAIT`) or a second value beside an address (`XFER_BUFFER_ACQUIRE`,
`DMA_REGION_ALLOC`). Each sets it on success and zeroes it on every error path.
After any other call its contents are unspecified. A mapping address
(`VM_MAP`, `XFER_BUFFER_ACQUIRE`, `XFER_BUFFER_MAP_BORROWED`,
`DMA_REGION_ALLOC`) is a user-slot address, below 2^63, so it shares RAX with
the negative codes. The per-call contract is the entry's `doc:` in
`abi/syscalls.yaml`. The refusals common to every call:

| Refusal                                       | Code                                 |
|-----------------------------------------------|--------------------------------------|
| NULL frame, or the calling process is gone    | `WASMOS_ERR_KERNEL_NO_CALLER`        |
| an argument that is not 32-bit clean          | `WASMOS_INVAL`                       |
| an address the calling context may not read or write as the call requires | `WASMOS_ERR_KERNEL_BAD_POINTER` |
| a permitted page with no RAM frame the kernel can hold | `WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE` |
| a number no system call carries, or any number with a bit above 31 set | `WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL`  |
| `WARP_RETURN` with no ring-3 WARP call active | `WASMOS_ERR_KERNEL_NO_RING3_CALL`    |
| `WARP_MEMORY_HELPER` or a WARP host-call number (0x100–0x1FF) from a thread with no ring-3 WARP call active | `WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL` |

The WARP host-call dispatch reads its call context from the caller's registers,
which the JIT's trampolines set for a WARP guest. Ring-3 code that is not a WARP
guest chooses its own registers, so `syscall_dispatch` serves the memory helper
and the host-call range only while the calling thread has a ring-3 WARP call in
flight (`thread_t.warp_r3_active`).

`THREAD_CREATE`, `THREAD_JOIN`, `THREAD_DETACH` and `WAIT` pass the process
layer's packed code through unchanged (`thread.*`, `process.*`,
`kernel.NO_SUCH_PROCESS`, `kernel.NOT_PARENT`); `IPC_NOTIFY` and `IPC_CALL`
answer the transport-axis `IPC_ERR_*` values. `MUTEX_TRY_LOCK` and
`MUTEX_UNLOCK` answer `-1` for every refusal of the user-mutex layer, so a
caller cannot tell those refusals apart (#740).

#### Argument Validation

- `syscall_arg_u32(raw, out)`: rejects if `raw >> 32 != 0` (no implicit truncation)
- `syscall_arg_i32(raw, out)`: rejects if `raw != sign_extended(int32_t(raw))`
- `syscall_arg_i32` covers the exit status of `EXIT`, `EXIT_REASON`, and
  `THREAD_EXIT`; `syscall_arg_u32` covers endpoints, tids, pids, and the
  `IPC_CALL` fields
- the libc wrappers pass an `i32` argument sign-extended, the only form
  `syscall_arg_i32` accepts
- the generated dispatch applies the same two checks to every `u32` and `i32`
  parameter of `abi/syscalls.yaml`, and `mm_user_range_permitted` to every `out`
  parameter

#### Native System Calls

Source: `abi/syscalls.yaml`, `src/kernel/syscall_native.c`,
`src/kernel/native_driver.c`, `src/kernel/include/native_driver.h`

Calls 19–55 are the native driver API as system calls: one call per entry of
the ring-0 function table `wasmos_driver_api_t`
(`src/drivers/include/wasmos_native_driver.h`) that calls 0–18 do not already
serve — console, framebuffer, port and register I/O, IPC endpoints and select
sets, transfer buffers, anonymous memory, DMA regions, the early log and the
startup record. The table itself is unchanged and ring-0 native services still
call through it; no loader starts a native service in ring 3 yet (#175).

Each call is a generated dispatch case and a hand-written body. The case
(`abi/generated/kernel/wasmos_syscall_dispatch.inc`) latches the argument registers,
zeroes the second result register, resolves the calling process (except for
`sched_ticks`, `early_log_size` and `ipc_endpoint_has_cap`, which act on no
caller), checks every 32-bit argument, runs the call's value check where the
IDL marks one (`precheck`: `console_read`, `early_log_copy`) and checks that
every address the call writes is writable by the calling context. A call
answers its refusals in that order, so the refusal of a value precedes the
refusal of a pointer. The body decodes and validates, then calls the same core
the table entry and the WASM host call of that name use: the `native_*`
functions of `native_driver.c` for transfer buffers, port I/O, the framebuffer
geometry and the startup record; `ipc.c`, `io_region.c`, `dma_region_reserve`
and `framebuffer.c` directly for the rest.

Guarantees:

- **The caller's context is the calling process's.** The table entries that
  take a context id (`ipc_send`, `ipc_recv`, `ipc_wait`, `ipc_select_*`,
  `ipc_peer_await`, `console_register_fb`) keep that argument slot, and the
  kernel never reads it: the IDL marks it `ignored`. A caller that writes
  another context's id there acts as itself.
- **No user address is dereferenced.** A body reaches user memory only through
  `mm_user_read` and `mm_user_write`
  ([06-memory-management.md](06-memory-management.md)), which copy between the
  range and kernel memory, so a value is checked on the copy the kernel uses. An
  address the call writes is checked before the call consumes anything — a
  message is not dequeued, a console byte not taken, for a buffer that cannot
  receive it.
- **Refusals are packed codes**, the core's own; the IPC calls answer the IPC
  layer's `IPC_ERR_*` values and `IPC_EMPTY` (1).
- **The gates are the WASM host calls' gates.** Port I/O asks
  `policy_authorize_io` for every byte of the access, register windows go
  through `io_region`, `dma_region_alloc` through `dma_region_reserve`
  (`dma.buffer`, the approved window, the page budget).
- **The framebuffer needs `mmio.map`.** `framebuffer_info`, `framebuffer_pixel`,
  `framebuffer_set_geometry`, `console_register_fb` and acquiring a
  `BUFFER_KIND_FRAMEBUFFER` object are refused with
  `WASMOS_ERR_KERNEL_NOT_AUTHORIZED` without it. `console_register_fb` also
  requires that the caller own the endpoint it registers and a mapped
  framebuffer object. A ring-0 image meets the same gate (#762): the ring-0
  table's `xfer_buffer_acquire` and `console_register_fb` entries call these
  system calls' bodies, and its `framebuffer_info`, `framebuffer_pixel` and
  `framebuffer_set_geometry` entries ask the bodies' `mmio.map` check
  (`sys_native_framebuffer_allowed`). The table's `framebuffer_info`,
  `xfer_buffer_acquire` and `console_register_fb` refuse with its NULL or -1
  (TODO(#583) in `native_driver.c`), the other two with
  `WASMOS_ERR_KERNEL_NOT_AUTHORIZED`.

Memory a call maps is recorded as a user region of the calling context, so a
later call accepts a pointer into it:

| Call                                | Window                                   | Backing |
|-------------------------------------|------------------------------------------|---------|
| `xfer_buffer_acquire`, `xfer_buffer_map_borrowed` | device window, `0x84_0000_0000`, 16 MiB per mapping | the object's frames, mapped eagerly; the region owns none |
| `vm_map`                            | `MM_USER_NATIVE_HEAP_BASE` `0x85_0000_0000`, 4 GiB | anonymous: the call reserves addresses only; each page gets a zeroed frame at first touch, freed by `vm_unmap` or at exit. No per-process limit (#784) |
| `dma_region_alloc`                  | `MM_USER_NATIVE_DMA_BASE` `0x86_0000_0000`, 4 GiB  | zeroed contiguous frames below 2 GiB the region owns, freed at exit |

`mm_user_region_place` and `mm_user_region_reserve` pick the lowest gap in a
window and leave one unmapped page between regions; `mm_user_region_remove` unmaps a whole region on every
CPU and frees the frames it owns. The framebuffer object is device memory:
mapped for the process, and not reachable as a system-call argument
(`WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE`).

#### IPC Call Pending Queue

Per-process pending-reply queue: `SYSCALL_IPC_PENDING_DEPTH = 8` entries.
Out-of-order replies are retained until `syscall_ipc_pending_take_request`
matches them by `request_id`. The kernel issues the request ids; user code never
supplies one. On queue overflow the oldest entry is dropped.

Reply authentication (`syscall_ipc_reply_authentic`): validates that
`resp.source == expected_source_endpoint` and that `ipc_endpoint_owner(resp.source)`
equals `expected_owner_context`. Mismatched source or owner → reply rejected.

---

### User-Origin Fault Containment

Source: `src/kernel/arch/x86_64/cpu_x86_64.c`

`x86_user_exception_handler(vector, frame)` contains the vectors below when
`(cs & 0x3u) == 0x3u` (CPL=3 at fault time); `#PF` goes through
`x86_page_fault_handler`. Any other exception vector raised from ring 3 (`#BR`,
`#NP`, `#MF`, `#XM`, and the rest) is not contained and panics the kernel (see
[Deferred Hardening](#deferred-hardening)).

**Termination policy**: `process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED)`
then `process_yield(PROCESS_RUN_EXITED)`. The faulting process is terminated; other
processes continue unaffected.

Covered exception vectors:

| Vector     | Name                | Fault class handled                   |
|------------|---------------------|---------------------------------------|
| `#DE` (0)  | Divide error        | terminate with reason marker          |
| `#DB` (1)  | Debug               | terminate with reason marker          |
| `#BP` (3)  | Breakpoint          | the gate has DPL 0, so a ring-3 `int3` arrives as `#GP` and terminates |
| `#OF` (4)  | Overflow            | terminate (the probe observes vector 13) |
| `#UD` (6)  | Invalid opcode      | terminate with reason marker          |
| `#NM` (7)  | FPU not available   | terminate (the probe observes `#UD`)  |
| `#GP` (13) | General protection  | terminate with reason marker          |
| `#SS` (12) | Stack-segment fault | terminate (the probe also accepts `#GP` and a user-to-kernel `#PF`) |
| `#PF` (14) | Page fault          | classified by `pf_classify_reason`    |
| `#AC` (17) | Alignment check     | terminate (the probe observes `#UD`)  |

#### Page Fault Classification

`pf_classify_reason(error_code, cr2, from_user)` → `pf_reason_t`:

| Reason                      | Condition                                                |
|-----------------------------|----------------------------------------------------------|
| `PF_REASON_USER_TO_KERNEL`  | from_user=1 AND cr2 outside `[USER_VA_MIN, USER_VA_MAX)` |
| `PF_REASON_UNMAPPED`        | present bit = 0                                          |
| `PF_REASON_EXEC_VIOLATION`  | instruction fetch bit = 1                                |
| `PF_REASON_WRITE_VIOLATION` | write bit = 1                                            |
| `PF_REASON_PROTECTION`      | present=1, not instruction, not write                    |

`USER_VA_MIN = 0x0000008000000000`, `USER_VA_MAX = 0x0000010000000000`. A
user-space attempt to access a kernel address produces `USER_TO_KERNEL`.

---

### Capability System

Source: `src/kernel/include/capability.h`, `src/kernel/capability.c`

Twenty capability kinds (`capability_kind_t`), stored as a bitmask per context.
[10-capability-and-policy.md](10-capability-and-policy.md) lists every kind, its
manifest name, and what it grants.

`CAP_ALL_MASK` has the low 20 bits set (`0xFFFFF`). The kernel context
(`context_id=0`) is initialized with `CAP_ALL_MASK`. User processes start with no
capabilities.

Capabilities are granted by name at spawn time via `capability_grant_name`. The
allowlist in `make_wasmos_app` is `ipc.basic` plus the 20 kind names. Packed apps
carrying unknown names are rejected at pack time, and the kernel refuses them
again at spawn admission (`capability_manifest_name_check`).

DMA capability additionally carries a spawn profile: `CAPABILITY_DMA_WINDOW_LIMIT=16`
physical address windows, direction flags, and a `dma_max_bytes` budget.

---

### IPC Control-Plane Isolation

Source: `src/kernel/syscall.c`

- **Endpoint ownership**: `syscall_ipc_call_kernel_endpoint_allowed` decides
  which kernel-owned endpoints a ring3 process may call via
  `WASMOS_SYSCALL_IPC_CALL`. It refuses every one with `IPC_ERR_PERM`; the only
  exception is the ring-3 test echo endpoint of a test build.
- **Request correlation**: every `IPC_CALL` carries a kernel-issued `request_id`;
  the kernel side matches replies by this ID and by source-endpoint owner. A reply
  to another issued ID is kept in the pending queue; one to an ID not issued yet
  is refused.
- **Source spoof prevention**: `syscall_ipc_reply_authentic` rejects replies
  where `resp.source` is either `IPC_ENDPOINT_NONE`, mismatched from the
  expected endpoint, or owned by a different context than expected.
- **Arg-width check**: endpoint arguments submitted as 64-bit values that exceed
  a valid 32-bit representation are rejected before use.

---

### Transfer-Buffer Isolation

Source: `src/kernel/include/xfer_buffer.h`, `src/kernel/xfer_buffer/xfer_buffer.c`

Processes share memory only through transfer buffers. Each buffer object is owned
by one context. Access requires:
- owning the object, or
- a borrow of it that carries the requested right (`BUFFER_BORROW_READ`,
  `BUFFER_BORROW_WRITE`)

Only the owner lends an object out, only the grantor of a borrow drops it, and a
reborrow carries a subset of the rights it derives from. A mapped window
(`xfer_buffer_cpu_pin`) holds references on its frames, and the revoke hook
detaches it when the borrow is dropped, the object is released, its ownership
moves, or its owner dies. The object model is in
[12-dma-transfers.md](12-dma-transfers.md).

---

### Ring3 Validation Gates

#### `run-qemu-ring3-test` / `strict-ring3`

`run-qemu-ring3-test` configures a wasm3 test tree at `out/<dir>/ring3`
(`WASMOS_RING3_SMOKE=y`, `WASMOS_PM_TEST_HOOKS=y`) and runs
`scripts/qemu_ring3_halt_test.py` against it; `ninja -C out/<dir> strict-ring3`
runs `run-qemu-test` and then `run-qemu-ring3-test` (`scripts/system/BUILD.py`). Markers in the serial output (x86_64 set):

**Syscall / basic isolation:**
- `[test] ring3 syscall ok`
- `[test] ring3 yield syscall ok`
- `[test] ring3 native abi ok`
- `[test] ring3 native gettid ok`
- `[test] ring3 native api syscalls ok` (the native driver API calls, self-checked by the probe)

**IPC enforcement:**
- `[test] ring3 ipc syscall ok`
- `[test] ring3 ipc syscall deny ok`
- `[test] ring3 ipc syscall control deny ok`
- `[test] ring3 ipc syscall arg width deny ok`
- `[test] ring3 ipc call ok`
- `[test] ring3 ipc call deny ok`
- `[test] ring3 ipc call perm deny ok`
- `[test] ring3 ipc call control deny ok`
- `[test] ring3 ipc call control endpoint deny ok` (emitted, not required by the script)
- `[test] ring3 ipc call correlate ok`
- `[test] ring3 ipc call err rdx zero ok`
- `[test] ring3 ipc call source auth ok`
- `[test] ring3 ipc call stale id deny ok` (emitted, not required by the script)
- `[test] ring3 ipc call out-of-order retain ok` (emitted, not required by the script)
- `[test] ring3 ipc call spoof invalid source deny ok` (emitted, not required by the script)
- `[test] ring3 ipc owner+sender stress ok` (emitted, not required by the script)

**Process-manager ownership:**
- `[test] pm wait reply owner deny ok`
- `[test] pm kill owner deny ok`
- `[test] pm status owner deny ok`
- `[test] pm spawn owner deny ok`

**Fault containment:**
- `[test] ring3 fault isolate ok`
- `[test] ring3 fault write reason ok`
- `[test] ring3 fault exec reason ok`
- `[test] ring3 fault ud reason ok`
- `[test] ring3 fault de reason ok`
- `[test] ring3 fault db reason ok`
- `[test] ring3 fault gp reason ok`
- `[test] ring3 fault of reason ok`
- `[test] ring3 fault nm reason ok`
- `[test] ring3 fault ss reason ok`
- `[test] ring3 fault ac reason ok`
- `[test] ring3 fault exit status ok`, and `[test] ring3 fault <class> exit
  status ok` for `write`, `exec`, `ud`, `gp`, `de`, `db`, `of`, `nm`, `ss`, and
  `ac`

On aarch64 the classes are `write`, `exec`, `ud`, `gp`, `bp`, and `ac`, and
`[test] ring3 fault bp reason ok` is required as well.

**Threading** (`scripts/qemu_ring3_halt_test.py --require-threading`, which
`run-qemu-ring3-threading-test` passes):
- `[test] ring3 thread start record ok`
- `[test] threading wait kill wake ok`
- `[test] ring3 thread create syscall ok`
- `[test] ring3 thread yield syscall ok`
- `[test] ring3 thread exit syscall ok`
- `[test] ring3 thread join syscall ok`
- `[test] ring3 thread join self deny ok`
- `[test] ring3 thread join helper ok` (emitted, not required by the script)
- `[test] ring3 thread detach syscall ok`
- `[test] ring3 thread detach invalid deny ok`
- `[test] ring3 thread detach helper ok` (emitted, not required by the script)
- `[test] ring3 thread detach join deny ok`

**Liveness / stress:**
- `[test] ring3 preempt stress ok`
- `[test] ring3 containment liveness ok`
- `[test] ring3 mixed stress ok`

#### `run-qemu-ring3-fault-storm-test`

Runs `scripts/qemu_ring3_fault_storm_test.py` (up to 3 attempts). Expected:
- `[kernel] kmain`
- `[test] ring3 fault bp exit status ok`
- `[test] ring3 containment liveness ok`
- `[test] ring3 mixed stress ok`
- at least two each of the `ring3 fault ud reason` and `ring3 fault gp reason` markers
- `[test] ring3 watchdog clean ok`
- `[test] sched progress ok`

Forbidden: `[watchdog] trap frame invalid cs=`, and the failure markers of the
mixed stress, containment liveness, and watchdog checks

---

### Structural Invariants

1. **pml4[0] is zero in all user roots.** `IDENTITY_PD_COUNT=0` is compile-time
   constant. `process_set_user_entry` strips and verifies before first ring3
   entry. The kernel root's bootstrap low slot is only ever deep-copied into a
   process root, never shared with one, and the copy is what the strip removes.

2. **`PT_FLAG_USER` is required for user-slot mappings.** The page-map path
   rejects user-slot addresses without the flag and kernel-slot addresses with it.
   No silent compatibility bridging.

3. **Fault termination status is always -11.** All covered user-origin exception
   vectors call `process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED)`. The status is deterministic
   and distinguishable from normal process exits.

4. **Capabilities are granted fail-closed at pack time.** `make_wasmos_app`
   rejects unknown capability names, and the kernel refuses to spawn a container
   that carries one.

5. **IPC reply authentication checks both source endpoint and owner context.**
   A process that can forge the source endpoint ID but not the owner context
   still fails `syscall_ipc_reply_authentic`.

6. **Transfer-buffer grants follow ownership.** Only the owner of an object can
   lend it out, only the grantor of a borrow can drop it, and a reborrow never
   widens the rights it derives from.

---

### Native Service Isolation

Native services are a first-class model: a native ELF (C or Zig), linked
against `libsys_native` (`src/libsys/native/` — the native service runtime:
IPC send/recv/loop, request/reply matching, endpoint-name resolution) plus the
kernel libc, packed into a `.wap` with `native = true` in its
`linker.metadata`, and loaded by the process manager alongside WASM services.
`gfx_compositor`, `font_service` and `net_stack` ship this way, as do the
native GPU drivers (`framebuffer`, `bochs`, `ramfb`). A native service is not
compiled into the kernel image.

The package header's `native_abi` decides where it runs
(`wasmos_app_native_privilege`, `src/kernel/wasmos_app.c`;
[Runtime and Packaging](13-runtime-and-packaging.md), "Native Payloads"):

- **`WASMOS_NATIVE_SYSCALL_ABI_TAG` — ring 3.** The image is built with
  `native(..., ring3=True)` (`scripts/buildgen/wasmos_rules.py`): it is
  linked at `MM_USER_IMAGE_BASE` with the libsys_native start file
  (`src/libsys/native/native_start.c`) as its ELF entry. At start,
  `native_driver_load_ring3` (`src/kernel/native_driver.c`) has the image
  checked by `native_image_check_ring3` (`src/kernel/native_image.c`), which
  refuses an image that is not `ET_EXEC` for this machine, a program-header
  table outside the file, a segment outside the file or the image window or
  with more file than memory bytes, a segment both writable and executable, a
  segment without `PF_R` (neither page-table format maps a user page present
  but unreadable, so such a segment could not be mapped as it asks), two
  segments that share a page, a second `PT_GNU_RELRO`, one that lies outside
  a writable segment or starts inside a page after bytes of that segment (lld
  starts the range inside a page together with its segment, which is
  accepted), and an entry point
  outside every executable segment. It gives each run of pages
  `native_image_plan_ring3` names zeroed frames of its own, fills them through
  the physmap, and records them at the link address as a user region
  (`mm_user_region_place_at`): readable, writable for `PF_W`, executable for
  `PF_X`. The pages of a `PT_GNU_RELRO` range, from the page it starts in to
  its end rounded down to a page, are a run of their own without write.
  The main-thread stack is an anonymous region of the `.wap` stack hint (64 KiB
  without one) in the `MM_USER_NATIVE_STACK_BASE` window, with an unmapped page
  below it. Nothing is mapped until first touch. The native subsystem's entry
  call then enters `_wasmos_native_start` in user mode (`process_enter_user`)
  and does not return. The start file fills a `wasmos_driver_api_t` in the
  image's own data from the system-call wrappers (`wasmos/syscall_native.h`),
  calls the manifest's entry with it, and ends the process with the EXIT
  system call; an entry return of -2 ends it `START_FAILED` with
  `WASMOS_ERR_DRIVER_ABI_MISMATCH` (EXIT_REASON), as a refused ring-0 start
  does. An entry that cannot be entered returns
  `WASMOS_ERR_APP_ENTRY_START_FUNCTION` from the entry call, the process
  ending `START_FAILED`. So the service's code is unchanged, and every call it makes is a system
  call ([Native System Calls](#native-system-calls)) the kernel checks against
  the calling process, whatever context id the caller names. A fault ends the
  process `FAULTED` with status -11
  ([User-Origin Fault Containment](#user-origin-fault-containment)), and the
  reap (`process_reap_teardown`) releases the instance, the borrows, the
  context's regions and frames, and the heap accounting.
- **0 — ring 0.** `native_driver_start` loads the image at its own link
  addresses and calls its entry on the process's kernel thread with a
  kernel-built table. Such a service is a separate process with its own entry
  and heap, but it is not memory-separated from the kernel, so a bug in it is a
  kernel compromise. TODO(#175): net_stack is the last service or driver
  that builds untagged; it moves to ring 3 in its own phase. The ring-0
  loader goes when it has (phase P6), and with it `examples/r0probe.wap`, the
  test probe built for ring 0, and the ring-0 half of
  `tests/test_framebuffer_gate.py`.
- **Any other value** is refused with `WASMOS_ERR_DRIVER_ABI_MISMATCH`: the
  image was built against a system-call table this kernel does not have.

The test probe `examples/c/native_ring3_probe` (`tests/test_native_ring3.py`)
exercises the ring-3 path: every call family of the table, a forged context
id, fault containment, and the release of a process's memory at exit.
`tests/test_font_service_ring3.py` checks that font-service runs at ring 3 and
that its measure and raster answers are the known-good ones;
`tests/test_gfx_compositor_ring3.py` checks that gfx-compositor runs at ring 3,
and the graphics-and-vt battery what it composites;
`tests/test_gpu_drivers_ring3.py` checks that the framebuffer driver serving
each display (bochs on x86_64 standard VGA, framebuffer on the virtio-gpu
scanout, ramfb) runs at ring 3, and `tests/test_vt_mode_regrid.py` and
`tests/test_ramfb_mode.py` that their mode changes reach the scanout.
`tests/test_framebuffer_gate.py` runs the probe's `fb-gate` mode from both
loaders (`examples/r3probe.wap`, and `examples/r0probe.wap`, the same source
built for ring 0 with only its `fb-gate` and `hold` modes): without `mmio.map`
neither gets the framebuffer geometry, the framebuffer object or the
controller role.

### Deferred Hardening

The following are intentionally left out of current scope:

- Moving the existing native services and drivers to ring 3 — see
  "Native Service Isolation" above and #175

- Process-local exception handling for the vectors ring 3 can still panic the
  kernel with, and a fault policy beyond -11 termination
  (`TODO(ring3-phase5)` in `cpu_x86_64.c`)
- Bootstrap low slot removal from kernel root (`TODO` in `paging_init`,
  `paging.c`)
- Expanded adversarial IPC coverage beyond current probes
