# WARP Ring 3 Execution

> **Documentation status: Implemented reference with deferred runtime work.**
> The ring-3 execution path is the only WARP execution model for exported
> functions, on x86_64 and aarch64. Open items are listed in §13.5.

This document is the engineering reference for WARP JIT execution in ring 3.
WARP runs on x86_64 and aarch64
([38-aarch64-platform.md](38-aarch64-platform.md)).
It is a companion to
`11-ring3-isolation-and-separation.md` (ring 3 kernel model) and should be
read alongside it.

## Current Implementation Status

Every WARP service, driver, and utility runs through this path:

- WARP exports execute from per-module user mappings with a dedicated user
  page-table root, ring-3 stack pages, and user-visible JIT/linear-memory
  aliases. A module's WASM start function runs there too, as the first ring-3
  call into the module (`warp_r3_take_start`): before the entry export of a
  single module, and before the relocations and constructors of a link set.
  The start function of a library `dlopen` links is called by libc's `dlopen`
  in ring 3, through the slot of the link set's table `dl_load` answers
  ([Dynamic Libraries](41-dynamic-libraries.md), "dlopen"). No guest code
  runs in ring 0.
- Hostcalls and export returns use ring-3 trampoline pages that raise a
  syscall back into the kernel (`int 0x80` on x86_64, `svc #0` with the number
  in `x8` on aarch64, where the entry is an `ERET` with the return trampoline
  in `x30`).
- The architecture-specific half is confined to `arch/warp_ring3_arch.h` and
  `src/kernel/arch/<arch>/warp_ring3_<arch>.c`: the stub machine code
  (`WARP_R3_HC_STUB_BYTES` per host-call stub), the transition into user mode
  (`arch_warp_r3_enter`, which also places the wrapper's return address), and
  where a host call's arguments live (`arch_warp_r3_hostcall_arg`, which the
  generated `wasmos_ring3_dispatch.inc` reads every argument through). The VA
  layout, syscall numbers, dispatch and address-space setup are neutral.
- Linear-memory growth is handled in the kernel wrapper layer by a ring-3
  memory-helper trampoline that remaps the module's user linear-memory window
  after WARP extends the backing allocation.

This document is the stable reference for the ring-3 model and its constraints.

---

## 1  Historical Root-Cause Analysis

This section records the bugs that motivated ring-3 execution. Its addresses and
call paths are those of the ring-0 design it replaced.

Before the ring-3 execution path, WARP ran entirely in ring 0 with the shared
kernel page table. Physical frames from
`pfa_alloc_pages_above(WASMOS_BUFFER_PHYS_LIMIT=64MB)` were
addressed through the kernel direct map `phys | kHalfBase`.  This creates
three aliasing classes that have all produced real bugs:

| Aliasing class                                               | Symptom                                                                                         |
|--------------------------------------------------------------|-------------------------------------------------------------------------------------------------|
| Buffer backing (phys [0,64MB)) vs WARP linear mem (phys [64MB,512MB)) | menu_bar's `ensureLinearSize` memset zeroed gfx-smoke window-2 framebuffer (fixed by partition) |
| WARP linear mem of process A vs WARP linear mem of process B | multiple potential cross-process corruptions                                                    |
| WARP JIT code vs WARP linear mem of the **same** process     | `commitVirtualMemory` memset zero-filled the calculator's JIT code → #UD panic                  |

The third class was the last major bring-up crash before the ring-3 execution
path became viable. It occurred because:

1. The calculator's JIT code is at, say, `phys_jit = 0x41dfcb0` (69 MB,
   canonical VA `0xffffffff841dfcb0`).
2. The calculator's WASM linear memory is reallocated to a base, say,
   `phys_lmem = 0x4100000` (65 MB).  The WARP capacity is 2 MB, so the linear
   memory occupies `[0x4100000, 0x4300000)` physically and canonical VA range
   `[0xffffffff84100000, 0xffffffff84300000)`.
3. `phys_jit = 0x41dfcb0` is inside `[0x4100000, 0x4300000)`.
4. When `ensureLinearSize(917KB)` is called for a later overlay probe, it calls
   `commitVirtualMemory(lmem_base + prev_usable, delta)`, which remaps the page
   at `0xffffffff841dfcb0` canonically (no-op in the PTE) then WARP immediately
   calls `std::memset(..., 0, delta)` over that range — zeroing the JIT code.
5. The next execution of the JIT code hits the zeroed page → `#UD`.

**With ring 3**, each WARP process has its own page-table root. JIT code is mapped
at `0x0000008000000000` and linear memory at `0x000000A000000000`. The guest
reaches neither the kernel aliases nor another process's memory.

---

## 2  Design Overview

```
Ring 0  (load, wasm_driver_start):
  AOT: WasmModule::initFromCompiledBinary(package's native binary)
  JIT: WasmModule::compile, then initFromCompiledBinary on the result
  warp_r3_setup            → user root, trampoline pages, ring-3 stack
  warp_mem_ring3_map_jit   → JIT frames at WARP_R3_JIT_BASE, R-X user
  warp_mem_ring3_map_linmem → linear-memory frames at WARP_R3_LINMEM_BASE, RW- user

Ring 0  (first call, warp_driver_ensure_started):
  republish linear memory, warp_r3_patch_basedata,
  warp_r3_take_start → the start function's wrapper VA

Ring 3  (warp_r3_call_wrapper: the start function, then warp_r3_call_export):
  arch_warp_r3_enter → entry stub → JIT wrapper at user VA
  Host call   → stub N → syscall 0x100 + N → warp_ring3_dispatch → back to ring 3
  Memory grow → memory-helper stub → syscall 17 → warp_r3_memory_helper
  Return      → return stub → syscall 16 → warp_longjmp to warp_r3_call_export
  Fault       → the architecture's user-exception handler → process exits (-11)
```

The syscall instruction is `int 0x80` on x86_64 and `svc #0` on aarch64.

`libs/warp` carries only the patches listed in `libs/SANCTIONED_PATCHES.md`: the
threads-proposal atomics, read-modify-writes included (on aarch64 with the
alignment trap, `ldaxr`/`stlxr` loops and the `DMB ISH` barriers that make them
sequentially consistent;
[Memory Management → WASM Atomics](06-memory-management.md#wasm-atomics)),
saturating float-to-int
conversions, and `dylink.0` linking
([Dynamic Libraries](41-dynamic-libraries.md)). Everything else is in the kernel
wrapper layer.

---

## 3  Memory Layout

### 3.1  Per-process user VA space

The user VA space is `[USER_VA_MIN, USER_VA_MAX)` = `[0x0000008000000000,
0x000000FFFFFFFFFF]` (pml4[1]).

The regions, as offsets from `USER_VA_MIN`:

| Constant                       | Offset          | VA              | Size    | Content | Flags |
|--------------------------------|-----------------|-----------------|---------|---------|-------|
| `WARP_R3_JIT_BASE`             | `+0x0`          | `0x8000000000`  | up to 512 MiB | JIT or AOT code | R-X user |
| `WARP_R3_LINMEM_BASE`          | `+0x2000000000` | `0xA000000000`  | up to 2 GiB | basedata and WASM linear memory | RW- user |
| `WARP_R3_HC_TRAMPOLINE`        | `+0x2080000000` | `0xA080000000`  | 4 KiB   | host-call stubs | R-X user |
| `WARP_R3_RET_TRAMPOLINE`       | `+0x2080001000` | `0xA080001000`  | 4 KiB   | return, memory-helper, and entry stubs | R-X user |
| `WARP_R3_STACK_BASE`           | `+0x2080002000` | `0xA080002000`  | 256 KiB | ring-3 stack and call frame | RW- user |
| `WARP_R3_FIBER_BASE`           | `+0x2100000000` | `0xA100000000`  | 32 × 32 MiB | fiber stacks of native-backed libraries | RW- user |
| `WARP_R3_STUBS_BASE`           | `+0x3000000000` | `0xB000000000`  | up to 32 GiB | cross-instance call stubs of a link set | R-X user |
| `WARP_R3_TABLE_BASE`           | `+0x3800000000` | `0xB800000000`  | up to 32 GiB | shared funcref table of a link set | R-- user |
| `WARP_R3_MEMBER_BASE`          | `+0x4000000000` | `0xC000000000`  | 32 × 8 GiB | member windows of link-set libraries | per part |

The constants are in `src/kernel/include/warp_ring3.h`. Member window *k*
(1..`WARP_R3_MEMBER_MAX` = 32) starts at `MEMBER_BASE + (k - 1) *
WARP_R3_MEMBER_STRIDE` (8 GiB) with the library's JIT code at its base (up to
2 GiB), the image of a native-backed library's payload at
`+WARP_R3_MEMBER_NATIVE_OFFSET` (2 GiB; up to `WASMOS_NLIB_MAX_IMAGE`, 1 GiB,
with its segments' permissions), and its linear-memory window at
`+WARP_R3_MEMBER_LINMEM_OFFSET` (4 GiB). The fiber region holds library *k*'s
stacks from `WARP_R3_FIBER_MEMBER_BASE(k)`, `WARP_R3_FIBER_STRIDE` (32 MiB)
apart: up to `WASMOS_NLIB_MAX_FIBERS` stacks of up to
`WASMOS_NLIB_MAX_FIBER_STACK` bytes, each below a page that is never mapped.
The fiber region and the last three rows are used by `dylink.0` link sets only
([Dynamic Libraries](41-dynamic-libraries.md#warp-one-instance-per-module),
"Native-Backed Libraries"); the stub region also holds the stubs of
`wasmos:native` imports (`arch_warp_r3_write_native_stub`).

> The linear-memory window is demand-committed over a non-relocating backing, a
> 2 GiB slot (see
> [§15 Linear Memory: Reserve-and-Commit](#15--linear-memory-reserve-and-commit-no-relocation)).
> WARP's per-instance basedata precedes the linear-memory base inside the window.

The bottom of the ring-3 stack is the call frame, which `warp_r3_call_export`
fills through the kernel alias (offsets from `WARP_R3_STACK_BASE`):

| Offset | Constant                       | Content |
|--------|--------------------------------|---------|
| `+0`   | -                              | proxy: user VA of the main module's basedata start (§7) |
| `+8`   | `WARP_R3_FRAME_SER_ARGS`       | up to four serialized `u64` arguments |
| `+40`  | `WARP_R3_FRAME_TRAP_CODE`      | trap code, 0 = none |
| `+48`  | `WARP_R3_FRAME_RESULTS`        | one result slot |
| `+56`  | `WARP_R3_FRAME_ENTRY_TARGET`   | JIT wrapper VA the entry stub jumps to |
| `+64`  | `WARP_R3_FRAME_ENTRY_SP`       | user stack pointer recorded by the entry stub |
| `+128` | `WARP_R3_FRAME_MEMBER_PROXIES` | proxies of link-set libraries, 8 bytes each |

### 3.2  Kernel dual-map

The kernel reaches the same frames through its own aliases for as long as the
WasmModule lives: JIT code through the physmap (`phys_to_virt(phys)`), linear
memory through its slot in the kernel's linear-memory window (§15), or through
the physmap while it is still in its initial contiguous block. Every physmap alias,
a JIT allocation's included, is read/write and never executable: the kernel writes
code through it and runs none of it. JIT code executes only through the user
mapping, in ring 3.

### 3.3  Physical zone allocation

Physical floors keep the allocations apart:
- Transfer-buffer backing: `pfa_alloc_pages_zeroed`, with no physical ceiling
- Linear memory: `pfa_alloc_pages_above(WASMOS_BUFFER_PHYS_LIMIT)`
- JIT code, trampoline pages, and ring-3 stacks:
  `pfa_alloc_pages_above(WARP_JIT_PHYS_MIN)` (256 MiB)

The separate JIT floor keeps a linear-memory zero-fill through the physmap off JIT
pages. Isolation between processes comes from the per-process address spaces, not
from the zones.

---

## 4  Hostcall Trampoline Page

### 4.1  Stub layout

One 4 KiB page holds `WARP_HC_MAX` (256) stubs of `WARP_R3_HC_STUB_BYTES` each.
Stub *N* raises syscall `WARP_HC_SYSCALL_BASE` (`0x100`) + *N* with the argument
registers untouched:

```asm
; x86_64, 8 bytes                       ; aarch64, 16 bytes
    mov  eax, 0x100 + N                     movz x8, #(0x100 + N)
    int  0x80                               svc  #0
    ret                                     ret
                                            brk  #0
```

`warp_r3_setup` (`src/kernel/warp/ring3_trampolines.c`) writes the stubs through
the page's physmap alias with `arch_warp_r3_write_hc_stub` and maps the page at
`WARP_R3_HC_TRAMPOLINE` R-X for the user.

`WARP_HC_MAX` bounds both the stubs in the page and the numbers the
dispatch accepts; the page holds exactly 256 stubs of aarch64's 16
bytes. `HC_COUNT`, the number of host calls in `abi/hostcalls.yaml`, must not
exceed it: `warp_ring3.h` asserts it at build time, because a host call
without a stub jumps into the zeroed rest of the page. Each entry in
`warp_wasmos_symbols_ring3()` has `ptr = WARP_R3_HC_TRAMPOLINE + N *
WARP_R3_HC_STUB_BYTES` for the Nth hostcall.

### 4.2  Return trampoline

The page at `WARP_R3_RET_TRAMPOLINE` holds three stubs
(`arch_warp_r3_write_return_page`):

| Offset  | Constant                       | Stub |
|---------|--------------------------------|------|
| `+0x00` | `WARP_R3_RET_TRAMPOLINE`       | raises `WASMOS_SYSCALL_WARP_RETURN` with the wrapper's return register as argument 0; never returns |
| `+0x10` | `WARP_R3_MEMHELPER_TRAMPOLINE` | raises `WASMOS_SYSCALL_WARP_MEMORY_HELPER` with the argument registers untouched and returns its result |
| `+0x20` | `WARP_R3_ENTRY_TRAMPOLINE`     | records the user stack pointer in the call frame and jumps to the wrapper stored there |

The return stub on x86_64:

```asm
    push rax                              ; the wrapper's return value
    mov  eax, WASMOS_SYSCALL_WARP_RETURN  ; 16
    pop  rdi
    int  0x80
    ud2
```

On aarch64 the return value is already in `x0`, syscall argument 0, so the stub is
`movz x8, #16; svc #0; brk #0`. The wrapper is entered as if called: its return
address, the top stack slot on x86_64 and `x30` on aarch64, is the return stub.

---

## 5  New Syscalls

Two syscalls belong to WARP (`src/kernel/include/syscall.h`), and one number range
is reserved for host calls:

| Number | Name | Arguments | Result |
|--------|------|-----------|--------|
| 16 | `WASMOS_SYSCALL_WARP_RETURN`        | 0: the wrapper's return register | none; the kernel resumes `warp_r3_call_export` |
| 17 | `WASMOS_SYSCALL_WARP_MEMORY_HELPER` | 0: least linear-memory length wanted, 1: basedata length, 2: the guest's `linMem` VA | user VA of the basedata start, 0 on refusal, or `~0` |
| `0x100`..`0x1FF` | host call `number - 0x100` | the call's own arguments | the call's 32-bit result |

`syscall_dispatch_call` (`src/kernel/syscall.c`) intercepts all three before its
ordinary switch. A `WARP_RETURN` outside a ring-3 call
(`thread_t.warp_r3_active` clear) answers -1.

### 5.1  Hostcall argument passing

The JIT calls a stub with the architecture's native calling convention, and the
stub leaves the argument registers alone. `arch_warp_r3_hostcall_arg(frame, i)`
(`src/kernel/include/arch/<arch>/warp_ring3_arch.h`) knows where argument *i* is:

| | x86_64 | aarch64 |
|---|---|---|
| Register arguments (`WARP_R3_HC_REG_ARGS`) | 6: `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9` | 8: `x0`..`x7` |
| First stack argument (`WARP_R3_HC_STACK_ARGS_AT`) | user `rsp + 8`, above the return address | user `sp + 0` |

Stack arguments take 8 bytes each. The stack pointer is the guest's to set, so the
dispatch first checks that every slot the widest call could read lies in the
ring-3 stack (`arch_warp_r3_hostcall_stack_ok`,
`WASMOS_RING3_HOSTCALL_MAX_ARGS`) and answers `WASMOS_ERR_KERNEL_BAD_POINTER`
otherwise.

The host-call C functions (`warp_ipc_send`, `warp_xfer_buffer_map`, etc.) take
`(arg0, arg1, ..., void *ctx_)`. The JIT passes the context pointer as the last
argument from its basedata; `warp_call_ctx` turns it into the caller's
`WarpCallContext` in the wrapper.

---

## 6  Execution Entry and Exit

### 6.1  Calling an export function

`wasm_driver_call` and `wasm_driver_call_unlocked`
(`src/kernel/warp_driver.cpp`) both reach `warp_r3_call_export`, which runs on the
calling thread:

1. `warp_r3_resolve_export` looks the export up in WARP's runtime and rebases the
   wrapper's address into the user JIT window. An address outside the compiled
   binary is refused. Failure is `WASMOS_ERR_APP_ENTRY_NO_EXPORT`.
2. The call frame (§3.1) gets the arguments (at most four `i32`), a zeroed trap
   code and result, and the wrapper's VA as entry target.
3. The thread saves its current page-table root in `warp_r3_old_cr3`, switches to
   the driver's user root, sets `warp_r3_active`, and takes a checkpoint in
   `warp_r3_jbuf` (`warp_setjmp`).
4. `warp_r3_entry_sp` and `cpu_set_kernel_stack` place the CPU's kernel entry stack
   below this frame, so a trap out of ring 3 cannot overwrite the frames that made
   the call. The scheduler republishes it when the thread resumes on another CPU.
5. `arch_warp_r3_enter` enters user mode at the entry stub with interrupts
   enabled, through `arch_user_enter_regs` (`src/kernel/include/arch/user_enter.h`:
   `iretq` or `ERET`), the transition the ring-3 native loader shares.
   `warp_r3_call_export` has marked the process user mode
   (`/sys/proc/<pid>/ring`). The wrapper's four arguments are the serialized arguments,
   the `linMem` VA, the trap-code slot, and the result slot. Every other register
   the guest could read is cleared on x86_64.
6. `WARP_RETURN` clears `warp_r3_active` and jumps to the checkpoint. The kernel
   restores the root first, then the interrupt state the call began in, then reads
   the trap code and the result through the stack's kernel alias.

The state is on the thread, not on `cpu_local`, because the guest can block in a
host call and resume on another CPU. The driver lock and the per-CPU runtime
binding are dropped before the entry
(`warp_driver_ring3_call_policy_resolve`), so neither is held while a guest runs.
`wasm_driver_call_unlocked` also drains the preempt guard, since ring-3 code must
be preemptible.

### 6.2  Alternately: helper thread model

Rejected alternative: a dedicated kernel helper thread entering ring 3 on behalf
of the module, with the caller blocked on it. The implemented form needs no second
thread, because the checkpoint lets the calling thread resume where it entered.

### 6.3  Fault handling

A CPU exception in ring 3 goes to the architecture's user-exception handler
(`x86_user_exception_handler` in `cpu_x86_64.c`; the lower-EL synchronous path in
`cpu_aarch64.c`). A fault it cannot resolve ends the process with status -11 and
`PROC_EXIT_REASON_FAULTED`; the ring-3 call never returns, and the module is torn
down when the process is reaped.

A WASM trap (bounds check, `unreachable`, stack fence) is not a CPU exception. The
JIT writes its code to the frame's trap slot and returns through the return stub;
`warp_r3_call_wrapper` logs `[warp] trap in <export>: ...` (`start function` for
a start function) and returns `WASMOS_ERR_APP_ENTRY_TRAPPED`. A trap in a single
module's start function ends the process with `WASMOS_ERR_APP_ENTRY_START_FUNCTION`,
one in a link-set module's with `WASMOS_ERR_DL_INSTANTIATE`; a trap in the start
function of a library `dlopen` links is a trap in the guest's own call, which
ends the process with `WASMOS_ERR_APP_ENTRY_TRAPPED`. A CPU exception in a start
function ends the process with -11 like any other ring-3 fault
(`tests/test_start_function.py`). The C++ exception checkpoint
(`warp_exception.h`) covers only WARP code running in ring 0: compilation, module
setup and export lookup, none of it guest code.

---

## 7  linMem Register Initialization

The wrapper takes `linMem` as its second argument: `WARP_R3_LINMEM_BASE` plus the
in-page offset of the kernel-side base, which is not page-aligned. After a host
call or a grow the JIT reloads it through a double-indirect pointer in the
basedata (`LINEAR_MEMORY_BOUNDS_CHECKS=1`), and WARP fills that field with kernel
addresses.

`warp_r3_patch_basedata` therefore rewrites the basedata once, after the start
function has run:

- `jobMemoryDataPtrPtr` points at the **proxy**, a slot at the bottom of the ring-3
  stack that holds the user VA of the basedata start; the JIT adds the basedata
  length to get `linMem`;
- `memoryHelperPtr` points at `WARP_R3_MEMHELPER_TRAMPOLINE`;
- `stackFence` is a real fence inside the ring-3 stack: 64 bytes above its base for
  a single module, `WARP_R3_LINK_SET_FENCE` (4096) for a link set, whose proxies
  lie below it; `nativeStackFence` is 4 KiB above that;
- `customCtxOffset` and `runtimePtrOffset` hold the call context and the runtime;
- the table, module-start, and link-status addresses are translated from the kernel
  JIT alias to the user JIT window.

A grow through the memory helper rewrites the proxy with the new basedata start.
The kernel itself keeps using its own alias of the same frames.

---

## 8  Symbol Table for Ring 3

`warp_wasmos_symbols_ring3()` (`src/kernel/warp/link.cpp`) expands the generated
`WASMOS_SYMBOLS` table (`abi/generated/c/wasmos_symbols_warp.inc`) once. Each
entry is a `vb::NativeSymbol` of `Linkage::DYNAMIC` whose `ptr` is the user VA of
its host-call stub.

Both load paths use this table. DYNAMIC linkage is required: a STATIC entry would
bake a kernel function pointer into the code, which ring 3 cannot call and which
`initFromCompiledBinary`, the last step of every load, rejects.

---

## 9  Hostcall Dispatch Table

`warp_ring3_dispatch(hc_id, frame)` (`src/kernel/warp/link.cpp`) calls
`warp_ring3_dispatch_table`, a `switch` over the `HC_*` ids generated from
`abi/hostcalls.yaml` into `abi/generated/c/wasmos_ring3_dispatch.inc`. Each case
reads its arguments through `arch_warp_r3_hostcall_arg` and calls the `warp_*`
function. A call that writes guest memory is refused with
`WASMOS_ERR_KERNEL_BAD_POINTER` when a range it would write overlaps a read-only
window (`warp_guest_out_writable`). An id without a case answers
`WASMOS_ERR_KERNEL_UNKNOWN_HOSTCALL`.

A host call's id is its position in `abi/hostcalls.yaml`, so the stub offset, the
symbol table, and the dispatch agree by construction
([ABI IDL and Error Model](34-abi-idl-and-error-model.md)).

---

---

## 10  Process State Additions

The ring-3 state is split between the driver and the calling thread.

Per driver, in `wasm_driver_t` (`src/kernel/include/wasm_driver.h`):

```c
uint64_t r3_user_root;   /* per-module user CR3 for ring-3 execution */
uint64_t r3_stack_phys;  /* per-module ring-3 stack physical base */
uint64_t r3_linmem_base; /* per-module user VA for WARP linMem register */
```

Per thread, in `thread_t` (`src/kernel/include/thread.h`):

```c
uint64_t warp_r3_old_cr3;    /* root to restore when the ring-3 call returns */
uint8_t warp_r3_active;      /* 1 while a ring-3 call is in progress */
warp_jmp_buf_t warp_r3_jbuf; /* checkpoint for WARP_RETURN */
uintptr_t warp_r3_entry_sp;  /* kernel stack pointer at the ring-3 entry, 0 outside a call */
```

`process_t` carries none of it. The driver's root is separate from the process's
own memory-context root.

---

## 11  Implementation Phases and File Checklist

The implementation is complete; the files are:

| File | Content |
|------|---------|
| `src/kernel/include/warp_ring3.h`              | VA layout, call-frame offsets, host-call number range |
| `src/kernel/include/arch/warp_ring3_arch.h` (and `arch/<arch>/`) | the architecture contract, stub size, argument access |
| `src/kernel/arch/<arch>/warp_ring3_<arch>.c`   | stub machine code and `arch_warp_r3_enter` |
| `src/kernel/arch/<arch>/user_enter_<arch>.c`   | `arch_user_enter_regs`, the transition into user mode |
| `src/kernel/warp/ring3_trampolines.c`          | `warp_r3_setup` / `warp_r3_teardown` |
| `src/kernel/warp/mem_utils_kernel.cpp`         | JIT and linear-memory allocation, publication into the user root |
| `src/kernel/warp/shim.cpp`                     | per-pid runtime heaps, linear-memory slots |
| `src/kernel/warp/link.cpp`                     | host-call bodies, symbol table, dispatch |
| `src/kernel/warp_driver.cpp`                   | module load, basedata patching, the ring-3 call, the memory helper, link sets |
| `src/kernel/syscall.c`                         | the WARP syscalls |

Every integration battery boots WARP and so exercises this path; the halt test
requires `[calculator] ready` (`scripts/qemu_halt_test.py`).

---

## 12  Key Invariants to Preserve

1. **WARP source is never modified** beyond `libs/SANCTIONED_PATCHES.md`. All
   other bridging is in the kernel wrapper.
2. **AOT modules use the same ring-3 path.** `initFromCompiledBinary` runs in
   ring 0; exports execute in ring 3.
3. **Host-call C functions are independent of the entry path.** The dispatch
   decodes the syscall frame and calls them with plain arguments.
4. **The host-call context is per pid.** Ring-3 execution does not change the pid.
5. **No low-zone changes.** Transfer-buffer backing has no ceiling, linear
   memory stays above 64 MiB, and JIT code above 256 MiB.
6. **Linear memory never relocates once it is in its slot** (§15), and JIT code and
   linear memory never share a user or kernel alias range.
7. **Nothing blocks between arming `warp_r3_active` and entering ring 3.** The user
   root is already loaded, and a context switch there would lose the root the call
   must restore.

---

## 13  Known Hard Problems

### 13.1  linMem base patching

WARP's `syncBasedataStart` writes kernel addresses. The ring-3 view does not read
that field: `jobMemoryDataPtrPtr` leads to the proxy slot (§7), which only the
kernel wrapper writes, so WARP's own update cannot break it.

### 13.2  Trampoline VA in DYNAMIC_LINK symbol table

WARP stores `NativeSymbol::ptr` in the link-data section, and JIT code reads it and
calls it. A kernel address there would fault at the first host call from ring 3;
this is why `warp_wasmos_symbols_ring3()` carries stub VAs (§8).

### 13.3  Stack fence

Every guest call, start functions included, runs in ring 3 against the fence
`warp_r3_patch_basedata` writes, inside the user stack, so unbounded recursion
ends as WARP's stack-fence trap and never reaches a kernel stack. The kernel
passes WARP no fence of its own: it calls no guest code in ring 0.

### 13.4  Guest memory in hostcalls

Host calls read and write guest memory through the kernel alias, resolved and
bounds-checked by `warp_mem`. The user-memory accessor (`mm_user_access`,
[06-memory-management.md](06-memory-management.md)) is not involved while that
alias exists.

- WARP's `getLinearMemoryRegion(offset, size)` with a non-zero size refuses a
  range it cannot commit (past the module's maximum, past 4 GiB) by THROWING,
  never by returning null. A host call reached from ring 3 runs with no
  exception checkpoint armed, and a throw there panics the kernel
  (`warp/cxx_abi.cpp`). Every host call that resolves a guest-supplied range
  therefore goes through `warp_mem`, whose `warp_linmem_probe` arms a checkpoint
  for that one probe and answers a refusal as `nullptr`
  (`src/kernel/warp/link.cpp`, `warp_exception.h`); a direct
  `getLinearMemoryRegion` call with a guest size is a kernel panic waiting for
  a bad pointer.
- A range past the live linear memory grows it, committing the pages on the
  kernel side only. `warp_mem` brings the ring-3 view up to the committed size
  (`warp_ring3_sync_linmem_user_window`) on every successful lookup before it
  returns: the guest's bounds check reads the grown size, and a page committed
  but not mapped for ring 3 faults on bytes the host call just wrote.
- The pointer `warp_mem` returns is valid only until something can move or
  extend linear memory (a later probe past the end, the memory helper);
  re-fetch it after such a call.

### 13.5  Open items

- W^X: the kernel alias of JIT code stays writable and executable
  (`mem_utils_kernel.cpp`).
- The entry stub's stack-pointer capture is a bring-up aid with a
  `TODO(smp-tlb)` for a cleaner path (`ring3_trampolines.c`).
- The bare -1 answers of `syscall_dispatch_call`, a stray `WARP_RETURN` among them,
  need packed codes (#727).
- libs/warp has not been audited for mutable state shared between modules beyond
  its file-scope statics (`FIXME(smp-warp)`, `src/kernel/warp/shim.cpp`).

---

## 14  Relation to Existing Ring-3 Infrastructure

The ring-3 model of `11-ring3-isolation-and-separation.md` provides:

- `paging_create_address_space()` / `paging_destroy_address_space()`: a user root
  that shares the kernel half
- `paging_map_4k_in_root(root, va, pa, flags)`: mapping into a specific root
- the user-exception handler: ring-3 fault, process ends
- the syscall entry (`int 0x80` / `svc #0`)
- `MEM_REGION_FLAG_USER` checks

WARP adds an execution model on top: JIT code at a user VA, host calls through
numbered stubs, and a return through a syscall instead of a process exit. Native
ring-3 processes enter through `process_set_user_entry` instead; WARP does not use
it.

---

## 15  Linear Memory: Reserve-and-Commit (no relocation)

**Status: implemented.** WARP keeps a module's linear
memory in a per-app 2 GiB slot of kernel VA, reserved once and committed on demand
(`src/kernel/linmem_slots.c`), and moves the block into the slot as described
below. Persistent shared
mappings such as the network ring transport depend on it
([Networking → Socket Data Plane](22-networking-virtio-net-and-stack.md#socket-data-plane--shared-memory-ring-transport-implemented-canonical)).

**Implementation (WARP).** WARP backs a module's linear memory with a
non-relocating, base-pinned per-app VA slot: `warp_linmem_move` /
`warp_linmem_grow` (`src/kernel/warp/shim.cpp`) reserve the slot VA once, commit
scattered physical pages on demand, and never move the base for the app's
lifetime — so any mapping into linear memory (a peer's lent buffer, dual-mapped JIT)
stays valid. The slot is armed at spawn by `warp_linmem_reserve_hint_for`
(`src/kernel/warp_driver.cpp`, from the module's declared heap size) into the
pid's own heap config, and claimed by that pid's first page-backed grow on the
CPU running it, so concurrent spawns on other CPUs can neither steal nor
overwrite an arming. A module whose linear memory never grows stays in its
initial contiguous block, which is never relocated because it never grows.

**Linear memory never relocates.** When the move into a slot fails (no slot free,
or a commit failed), the grow fails and the module is refused with
`[warp] linear memory of pid N has no slot ...`; there is no relocating fallback.
A relocating block is incompatible with buffer overlays: an overlay remaps pages
of the block's kernel alias and its unmap clears them, so a later grow would copy
the block through the hole. The pool lives in `src/kernel/linmem_slots.c`. Its slots are 2 GiB strides
of a window spanning the kernel half's top-level entries 256 to 509, below the
physmap's entry 510 (65024 slots, `WARP_LINMEM_*` in `vm_layout.h`); its state is made in chunks as slots are first held and never
freed, and the lowest free slot is handed out first, so the VA and page tables in
use follow the number of processes running at once. Allocation failure is the
only refusal: memory to back the slots runs out long before the window. On
aarch64 the window's tables hang off the TTBR1 table every address space shares;
on x86_64 they are made in the kernel root, and a user root copies an entry when
a page-table walk or a kernel page fault meets it missing
(`paging_sync_linmem_window`). `sysinfo` prints the pool's use through the
`linmem_slots` host call, and the boot option `linmem.slots=N` lowers its limit
(how `tests/test_linmem_slots.py` runs it out). Driver-owned pinned DMA regions use `warp_region_alloc`
(`src/kernel/warp/link.cpp`); virtio-net's virtqueues and RX/TX pools run on it.

**The ring-3 view follows every grow.** A ring-3 guest reaches linear memory
through its own user mapping at `WARP_R3_LINMEM_BASE`, which covers the pages
committed when it was last published (`warp_mem_ring3_map_linmem`). Linear
memory grows in two places and both re-publish it: the guest's own grow
request (`warp_r3_memory_helper`, after its bounds check fails) and a host
call that reaches a range past the live size (`warp_mem` in
`src/kernel/warp/link.cpp`, which grows through `ensureLinearSize`). The second
matters because the guest's bounds check then reads the grown live size and
asks for nothing: without the re-publish it would reach a page that is
committed but unmapped for ring 3, on the bytes the host call just wrote
(`tests/test_linmem_host_write.py`). The guest's grow request asks WARP for
the whole 4 KiB page its access needs (`warp_r3_linmem_request_len`,
`src/kernel/include/warp_ring3.h`): WARP extends the live size to exactly the
length it is asked for, and a byte-exact length would make the next write
past it trap again, every few bytes through fresh memory (#1198). The rounded
length stays inside the formal size whenever the exact one does, since that
is a whole number of 64 KiB wasm pages. `warp_mem` brings the view up to the
committed size on every successful lookup, not only on one that grew, so a
publish that failed part-way is completed by the next lookup rather than
leaving a grown live size over unmapped pages; the publish is incremental.
That rests on the publication state, which has two homes. A block in a
dedicated VA slot publishes through a state per slot, held in chunks made as
slots are first published: a slot has one owner at a time, and releasing the slot
(`warp_mem_ring3_linmem_slot_forget`) clears it, so the next owner -- whose root
may be a recycled frame of the old one -- is published in full. A block still in
the legacy contiguous layout publishes through an entry keyed by root, held from
its first publish until `warp_mem_ring3_release_root`: when the block moves into
a slot, or when `wasm_driver_stop` tears the root down, before
`warp_r3_teardown` destroys it. The ring-3 root is the driver's own, not the
process's memory-context root, so the release is keyed by it. Every live legacy
root has an entry of its own, in a list that grows with the number of roots and
has no capacity: an entry shared by two roots would make every dispatch of
either a full republish, one cross-CPU TLB shootdown per committed page.

### 15.1  The problem it removes

WARP on its own grows linear memory by **reallocating and copying** the backing
block. That relocation is the root of an entire bug class: any party holding a physical address (or a mapping)
into linear memory — a peer that shares a region, the JIT code dual-mapped in
the same higher-half window (§1 aliasing class 3) — is silently left pointing at
the *old* pages after a grow. Memory barriers do not help; it is a
wrong-physical-page problem, not a stale-cache problem.

Relocation is a property of the backing allocator, not a hardware requirement.
The slot makes the backing **non-relocating**.

### 15.2  The model

Reserve a **2 GiB** VA slot per module (`WARP_LINMEM_VA_STRIDE`; VA only — no
physical pages committed until needed), then **commit on demand**
as the module grows, like the generic `mm_context` demand-mapping
model ([Memory Management → Demand Mapping](06-memory-management.md#demand-mapping-and-page-fault-handling)).
`memory.grow` becomes "commit N more pages at the current tail" — it allocates
physical frames and maps them at the already-reserved higher offsets. The
physical page backing any given linear-memory offset is then **stable for the
module's lifetime**:

- offset → physical mapping never changes → no holder is ever left stale;
- `commitVirtualMemory`'s zero-fill only ever touches genuinely new pages;
- aliasing class 3 (JIT vs linmem, same process) cannot recur, because JIT code
  lives in its own reserved sub-region and linmem pages are committed, never
  moved over it.

### 15.3  Pinned-VA arena sub-range

Mappings that must hold a stable VA for their lifetime (transfer-buffer overlays,
block-buffer windows, DMA regions, network rings) are placed **above the module's
formal memory size**, which the mapper then raises over them, or in a free part of
the process's **window arena**, the ranges earlier placements raised the size over
(`linmem_window_arena.h`). There is no fixed arena range at the top of the slot.
`memory.grow` returns only pages above the formal size, so the guest's allocator is
never handed a window. A window's PTEs are established at map time and owned solely
by the mapper, `warp_linmem_place_phys`; the grow path does not touch them.

This is what makes a persistent shared mapping safe: the overlay never moves and
has a single PTE owner, so the app and its peer reference the same physical pages.
In a dylink.0 link set the library instances' windows alias the
main slot's frames with the main slot's access, page by page; placing or
detaching a window re-points them too
([Dynamic Libraries → WARP: One Instance per Module](41-dynamic-libraries.md#warp-one-instance-per-module)).
A slot is published into ring 3 with the access its kernel alias grants, so a
read-only window is read-only in every ring-3 view of it.
The constraint behind the design is that a WASM app
can only dereference addresses inside its own linear memory, so windows must
live inside it (native peers have a normal address space
and are unconstrained). See
[Memory Management → Pinned VA Arena](06-memory-management.md#pinned-va-arena-buffer-overlays-rings-and-any-stable-mapping).

### 15.4  Accounting impact (ps)

Reserved VA is not resident memory: `process_stats_t.linmem_bytes` reports the
linear memory the runtime has *committed* for the process
(`wasm_runtime_mem_usage`), not the slot size, and `mem_total_bytes` adds kernel
stacks and the runtime's other allocations. See
[Memory Management → Kernel Alias and Linear-Memory Slot](06-memory-management.md#kernel-alias-and-linear-memory-slot) (Accounting).
