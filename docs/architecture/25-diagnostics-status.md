## Diagnostics and Testing

> **Documentation status: Implemented reference.** Everything described here is
> implemented.

This document describes the WASMOS diagnostic infrastructure: the serial output
pipeline, kernel logging, the trace macro system, the keyboard input ring,
exception reporting, debug hooks, and the Python-over-QEMU integration test framework.

Implementation status snapshots belong in `docs/STATUS.md`, not here.

---

### Serial Output Pipeline

All kernel diagnostic output routes through `src/kernel/serial.c`, which writes
the console UART through `arch_console_uart_*` (`include/arch/arch_platform.h`):
COM1 (a 16550 at port `0x3F8`) on x86_64, the PL011 at `0x09000000` on aarch64
(`arch/aarch64/platform_aarch64.c`). The register setup below is x86_64's.

#### COM1 Initialization

```c
#define COM1_PORT 0x3F8
```

`serial_init()` configures COM1 at startup:

| Register       | Value | Effect                                |
|----------------|-------|---------------------------------------|
| `COM1+1` (IER) | 0x00  | Disable all interrupts                |
| `COM1+3` (LCR) | 0x80  | Enable DLAB for baud rate divisor     |
| `COM1+0` (DLL) | 0x01  | Divisor low byte → 115200 baud        |
| `COM1+1` (DLH) | 0x00  | Divisor high byte                     |
| `COM1+3` (LCR) | 0x03  | 8 bits, no parity, 1 stop bit         |
| `COM1+2` (FCR) | 0xC7  | Enable FIFO, clear, 14-byte threshold |
| `COM1+4` (MCR) | 0x0B  | DTR, RTS and OUT2 set (IRQ line on)   |

TX is polled (spin on bit 5 of status register `COM1+5`). Every `\n` written
via `serial_write` emits a preceding `\r` for QEMU's `-serial mon:stdio` mode.

#### Locking Model

| Function                         | Lock behavior                             |
|----------------------------------|-------------------------------------------|
| `serial_write(s)`                | Acquires `g_serial_lock` spinlock         |
| `serial_printf(fmt, ...)`        | Acquires spinlock; 512-byte format buffer |
| `serial_write_unlocked(s)`       | No lock; preemption disabled for the whole write |
| `serial_printf_unlocked`         | No lock; 512-byte format buffer           |
| `serial_write_hex64(v)`          | Locked; `0x`, 16 digits and a newline     |
| `serial_write_hex64_unlocked(v)` | Unlocked                                  |

The unlocked variants are used in exception and fault handlers where acquiring
the spinlock would be unsafe.

Until the vt registers its console ring (`klog_register_ring`), and after it has
released it, every write is transmitted by the kernel itself
(`com1_serial_put_char`). In between, locked writes are published into that ring
and the vt is the writer of COM1 (doc 19, "Output Sinks"); kernel log the ring
cannot take stays in the kmsg ring and is published from there
(`klog_backlog.h`). Unlocked writes always go to COM1 directly, since the ring's
consumer may be what failed.

The remote serial driver endpoint (`serial_register_remote_driver`) is used for
read requests only: per-character IPC on the write side would overflow the
32-slot endpoint queue for strings longer than 32 bytes and reorder output.

#### Kernel Log Ring (kmsg)

Every kernel-log write — locked, unlocked, and before the vt exists — is
appended to the kmsg ring (`src/kernel/kmsg.c`, `kmsg.h`), owned by `serial.c`.
Console output of a process with a controlling slot is not kernel log and never
enters it. Text is stored as written, with `'\n'` line ends; a consumer that
needs CRLF (the COM2 replay) expands it.

```c
#define KMSG_SIZE 65536u
typedef struct {
    uint64_t next;              /* sequence number of the next byte appended */
    uint8_t  data[KMSG_SIZE];
} kmsg_t;
```

Each byte's sequence number is the count of bytes logged before it. It is
64-bit and never wraps, so the oldest retained byte is `next - KMSG_SIZE` once
the ring is full and 0 before.

Three readers, two access styles:

| Reader | Access | Notes |
|---|---|---|
| framebuffer drivers (boot replay), kernel-log port (COM2 replay) | `serial_early_log_size` / `serial_early_log_copy`: offset from the oldest retained byte | unlocked; a concurrent write can tear the copy |
| `dmesg` (guest, `kmsg_read` host call) | `serial_kmsg_read(&seq, dst, len)`: by sequence number | under `g_serial_lock`; bounced in 256-byte pieces |

`kmsg_read` copies from `*seq` and writes back the sequence number of the first
byte copied. A `*seq` older than the oldest retained byte starts at the oldest
one, so the difference is exactly what the reader lost to overwrite; `0` reads
from the start. A read assembled from several bounce pieces stops at the first
piece that no longer continues the previous one, so it never returns a gap.

A reader can sleep instead of polling: `kmsg_subscribe(endpoint)` registers an
endpoint the caller owns (`kmsg_notify_t`, `KMSG_SUBSCRIBER_MAX` = 4 slots, one per process; a full
table is `WASMOS_ERR_KERNEL_NO_SUBSCRIBER_SLOT`). Each kernel-log append only
marks every subscription owed; `kmsg_poll()`, called from the scheduler loop
beside `klog_poll()`, sends one payload-less `WASMOS_IPC_KMSG_NOTIFY` per
batch. A subscription whose endpoint its context no longer owns (the process
exited) is dropped there, and also when the table is full, before a new
subscriber is refused. A notify that could not be queued stays owed and is
retried on a later pass, without re-notifying the others. The protocol lives in
`kmsg.c` behind callbacks for the lock, liveness and sending, so it is tested on
the host; liveness checks and sends run with the serial lock released. The `logger`
service ([Drivers and Services](15-drivers-and-services.md)) is the subscriber
that writes `/var/log/messages`.

#### High-Alias Mode

After the kernel relocates to the higher-half virtual address, `serial_enable_high_alias(1)`
is called so that logging works under a root with no low identity mapping: the
writers reach their own state through `*_slot()` accessors that add the
higher-half offset, and rebase a string pointer that lies in the kernel image's
low window (`serial_ptr_needs_kernel_alias`, `__kernel_start`..`__kernel_end`).
Any other pointer is used as given.

---

### Kernel Log API

`src/kernel/klog.c` wraps `serial_write`:

```c
void klog_write(const char *s);
void klog_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
```

`klog_printf` uses a 512-byte stack buffer. These are the standard log functions
for non-trace kernel messages.

---

### Trace Macro System

`src/kernel/include/serial.h` defines the trace macros:

```c
#ifndef WASMOS_TRACE
#define WASMOS_TRACE 0
#endif

#if WASMOS_TRACE
#define trace_write(s)           serial_write(s)
#define trace_write_unlocked(s)  serial_write_unlocked(s)
#define trace_do(...)            do { __VA_ARGS__; } while (0)
#else
#define trace_write(s)           ((void)0)
#define trace_write_unlocked(s)  ((void)0)
#define trace_do(...)            ((void)0)
#endif
```

Enable with the Kconfig symbol `WASMOS_TRACE`:
`./configure out/<dir> --set WASMOS_TRACE=y` (or `ninja -C out/<dir> menuconfig`).
The `kernel` toolchain profile (`scripts/buildgen/toolchains.py`) passes it as
`-DWASMOS_TRACE=<0|1>`.

When `WASMOS_TRACE=1`:
- `[init]` process manager and boot-module spawn progress
- Timer tick progress markers (timer.c)
- IPC ownership and scheduler transition traces throughout the kernel

When `WASMOS_TRACE=0` (default): all of the above are compiled to no-ops;
only always-on log calls (`klog_write`, `serial_write`, `serial_printf`)
remain active.

---

### Copy Trace

The copy trace times libc's `memcpy`, `memmove` and `memset` in guests with the
kernel's nanosecond clock (`timer_now_ns`, doc 07, "Nanosecond Clock"). It is
the Kconfig switch `WASMOS_TRACE_MEM` (default off; a trace tree is a defconfig
plus `configs/fragments/trace-mem.config`), passed as `-DWASMOS_TRACE_MEM=<0|1>`
to the kernel and to libc's objects.

**Spans.** The host calls `trace_begin(kind)` and `trace_end(kind, bytes)`
(`abi/hostcalls.yaml`, kinds `WASMOS_TRACE_KIND_*` in `abi/constants.yaml`)
open and close a span on the calling thread. The kernel reads its clock as the
last thing `trace_begin` does and the first thing `trace_end` does, and adds
the span to the calling process's totals for its kind and log2 size bucket:
calls, bytes and nanoseconds (`src/kernel/trace_span.c`). Bucket 0 holds 0
bytes; bucket `b` holds `[2^(b-1), 2^b)`. Spans do not nest; a `trace_end`
without its open span records nothing and answers `WASMOS_NOENT`. The kinds
are not specific to libc: any code can time a region the same way once its
kind is added to the IDL.

**libc.** With the switch on, `src/libc/src/mem_trace.c` defines the three
public functions as a span around the untraced ones `mem.c` then defines, in
`libc.a` and `libc.wlp` alike; a call between them stays untraced. The first
call in a module issues 64 empty `WASMOS_TRACE_KIND_CALIBRATE` spans.
Native payloads' copies of `mem.c` are never traced.

**Overhead.** A span holds the guest's work plus the return from one host call
and the entry into the next. An empty span measures that pair alone; the
kernel keeps the cheapest as the pair's cost and subtracts it once per call
from the reported net time. A small copy's net time is therefore the
difference of two numbers of the same size and only approximate, and every
span is quantised to the clock counter's period (41.7 ns on Apple's 24 MHz
generic timer, 16 ns on QEMU TCG's 62.5 MHz one; 4 ms on an x86_64 CPU without
an invariant TSC, where the trace is useless). Totals over many calls average
the quantisation out. Every traced call costs two host calls, about 1 µs on
aarch64 under HVF.

**Report.** When a process is reaped, the kernel logs its totals, one whole
line per kind and bucket that saw a span, then the calibration:

```
[memtrace] pid=66 name=memtrace-probe op=memcpy bucket=65536 calls=37 bytes=2424832 ns=838127 net_ns=788806
[memtrace] pid=66 name=memtrace-probe op=calibrate pairs=65 min_ns=1333 mean_ns=1816
```

`bucket` is the bucket's lower bound in bytes, `ns` the raw span time and
`net_ns` the time less `calls × min_ns`, saturating at 0. Only the reap
reports: a service that never exits reports nothing.

**Without the switch** libc makes no trace call, the process and thread
records carry no trace fields, and the two host calls answer
`WASMOS_UNSUPPORTED`; a module whose first `trace_begin` is refused stops
tracing. Tests: `tests/unit/test_trace_span.c` (spans, buckets, refusals,
report), `tests/test_mem_trace.py` (`examples/c/memtrace_probe`: the host
calls' answers on every tree, and on a trace tree the workload's exact calls
and bytes in the report, through `libc.a` and `libc.wlp`).

---

### Keyboard Input Ring

A 64-byte ring (`g_input_ring[INPUT_RING_SIZE]`) holds bytes pushed
through the `wasmos_input_push` host call until `wasmos_input_read` takes them:

```c
#define INPUT_RING_SIZE 64
void serial_input_push(uint8_t ch);   /* drops the byte when the ring is full */
int  serial_input_read(uint8_t *out); /* 1 = a byte, 0 = empty; never blocks  */
```

It is independent of `wasmos_console_read` (doc 17) and of the vt's slot input
queues, which carry terminal input (doc 19). No component of the tree uses the
two host calls.

---

### Exception Reporting

The functions below are x86_64's. On aarch64 `src/kernel/arch/aarch64/cpu_aarch64.c`
logs a fatal exception with its kind, `esr` and `far`, records the exception
frame's `elr`, `sp`, `x29`, `x30` and `spsr` as the panicking CPU's context
(`kpanic_capture_origin`), so its dump entry and backtrace start at the faulting
instruction (for an SError, which is asynchronous, where it was taken), and
panics with `esr` and `elr` (`aarch64_unhandled_exception`). Every SYNCHRONOUS
exception taken from EL0 is contained instead: an instruction or data abort `mm_handle_page_fault`
cannot resolve logs `[cpu] user page fault terminate pid=... ec=..`, and every
other synchronous class -- an undefined instruction, `BRK`, a PC alignment
fault -- logs `[cpu] user exception terminate pid=... ec=..`; both carry `esr`,
`far` and `elr` and end only the process. An SError is not contained from
either level: one taken from EL0 still takes the fatal path (#283).

Two functions in `src/kernel/arch/x86_64/cpu_x86_64.c` handle fatal exceptions:

#### `x86_exception_panic(vector)`

Captures `RIP`, `CS`, `RFLAGS`, `CR3`, and optionally `CR2` (for vector 14)
via inline assembly. Reports to serial and renders the framebuffer panic screen.

#### `x86_exception_panic_frame(vector, regs)`

Used when the IDT stub provides the saved GPR block plus the exception frame.
The register block is laid out as `PUSH_REGS` (`rax..r15`, with `rbp` at slot
10 from the saved-stack base), followed by the exception frame
`[err, rip, cs, rflags, rsp, ss]`. Every stub hands over that error-code
form: a vector the CPU pushes no error code for gets a zero in the slot from
its stub (`DECL_EXC`; `DECL_EXC_ERR` for the six vectors that carry one). The
reported `rsp` is the saved one, which long mode pushes for ring-0 exceptions
as well as ring-3 ones. The panic path snapshots the fault-time `rbp` before
entering `kpanic()`, so the panicking CPU reports the interrupted call chain
rather than a `kpanic()`-internal one.

The boot option `debug.exception_test=<vector>` raises an exception in ring 0
from a stack of its own, after logging the pc and sp the dump must report:
on x86_64 vectors 1 and 5; on aarch64 the `ESR_EL1.EC`, 0 (`UDF`) or 60
(`BRK`), raised from a leaf called with `bl` and x29 zero, which also logs the
return address the dump's first backtrace frame must recover from LR.
`tests/test_exception_dump.py` compares them.

The boot option `debug.leak_test=1` runs build-and-teardown cycles -- an
address space with a cloned low slot, the same with the slot stripped, and on
an x86_64 WARP kernel a WARP ring-3 setup -- on the boot CPU before the other
CPUs start, logging `pfa_free_bytes()` before and after each run;
`tests/test_teardown_leaks.py` requires the two to match.

The fatal panic dump prints per-CPU backtraces in this style, resolving
kernel return addresses through a build-generated symbol table:

```
================= KERNEL PANIC =================
reason : cpu_exception
a=000000000000000e b=ffffffff80001234
cpus=4  panicking_cpu=1
--- CPU 1 captured=1 pid=24 tid=33 ---
    rip=ffffffff8021df7d rsp=ffffffff803d84c0 rbp=ffffffff803d85b0 rflags=0000000000010092
    backtrace:
    [0] ret=ffffffff8021d8e1 (symbol_name)
    [1] ret=ffffffff8020245e (symbol_name)
```

An exception-specific preamble precedes it, also through the unlocked writers:

```
[cpu] exception vector=<hex16>
[cpu] err=<hex16>
[cpu] rip=<hex16>
[cpu] cs=<hex16>
[cpu] rflags=<hex16>
[cpu] cr2=<hex16>         (only for vector 14, #PF)
[cpu] linmem-fault slot=<n> owner_pid=<n> off=<hex16> reserved=<0|1> present=<0|1>
                          (only when cr2 lies in a linear-memory slot)
[cpu] frame=<hex16>
[cpu] pid=<decimal>
[cpu] name=<string>
[cpu] stack base=<hex16>
[cpu] stack top=<hex16>
[cpu] ctxsw out|in|restore ctx=<hex16> rip=<hex16> rsp=<hex16> rflags=<hex16>  (three lines)
[cpu] rip bytes ...       (16 bytes, only when RIP is inside the kernel image)
[cpu] cr3=<hex16>
```

#### Stopping the Other CPUs and the Thread Table

`kpanic()` (`src/kernel/kpanic.c`) prints one dump: the first CPU to arrive
stops the others (an NMI on x86_64), waits a bounded time for each to record its
registers, and prints every CPU's frame and a backtrace of at most 16 frames. A
CPU that recorded nothing prints `<no NMI capture ...>`.

#### Diagnosis Requests and the Per-CPU Block

A diagnosis request from outside dumps where every CPU is and what every thread
waits on, and the machine goes on. It arrives as:

| Architecture | Request | Reaches |
|---|---|---|
| x86_64 | the QEMU monitor's `nmi`; an NMI outside a panic is foreign to the kernel (`kpanic_nmi`) | CPU 0: QEMU delivers it through each CPU's LAPIC LINT1, and only the boot CPU's LINT1 is NMI (set by the firmware; `lapic.c` programs LINT0 only) |
| aarch64 | a byte on the **diagnosis doorbell**: a second PL011 the kernel owns (`diag_doorbell.h`, `diag_doorbell_aarch64.c`), named by `debug.diag_doorbell=<base>,<gsi>`; its receive interrupt is a Group 0 SPI, taken as an FIQ | the boot CPU, even with IRQs masked or inside an IRQ handler |

QEMU's aarch64 `virt` machine has no NMI for the monitor to raise (`Error:
machine does not provide NMIs`, QEMU 10.0 and 11.2, KVM, HVF and TCG, GICv2 and
GICv3), hence the doorbell. The firmware cannot name the doorbell UART: QEMU's
DBG2 lists only the console UART (checked on QEMU 11.2 with and without a second
`-serial`), and the DSDT that describes the second one is evaluated in user
space; the boot option names it instead. The option is a claim the kernel
checks: it reads the UART's identification registers through a load whose
external abort it catches, and boots without a doorbell
(`[diag] doorbell: no PL011 answers at ...`) unless they name a PL011. QEMU 8.2's
`virt` (Ubuntu 24.04, the hosted aarch64 CI runners) maps no second UART, so
there the harness adds neither the option nor the socket (doc 27) and a
diagnosis has no aarch64 trigger (#1026). The kernel owns the UART from the
claim on: the process manager refuses a driver grant of its register page or its
interrupt (`KERNEL_OWNED_DEVICE`, `pm_caps_refusal`; a requester without
`spawn.grant` is refused `GRANT_NOT_AUTHORIZED` first, whatever it names), `irq_register` and
`irq_configure` refuse its line (`WASMOS_ERR_IRQ_KERNEL_OWNED`), and
device-manager logs `not driving the device of ...: it belongs to the kernel`
and gives the rule up.

The receiving CPU runs `kpanic_diag_request()` (`kpanic.c`) from its FIQ or NMI
handler. It prints `[nmi] <source> cpu=N rip=...` (`unexpected NMI` on x86_64,
`diag doorbell` on aarch64), opens a round (`diag_cpus.h`) asking every online
CPU, records its own state, and signals the others: the dedicated diagnosis SGI
(`GIC_SGI_DIAG`, Group 0 at `GIC_DIAG_PRIORITY`) on aarch64, an NMI to each
target on x86_64. Each asked CPU records its interrupted pc, sp, fp, flags, mode,
pid, tid and a frame-pointer backtrace of at most 16 frames into its own slot
(`kpanic_diag_answer`) and returns; it never forwards. The backtrace, and the
panic dump's per-CPU one, come from `backtrace_interrupted` (`backtrace.h`):
when the interrupted function's frame record is not linked (its prologue, a
shrink-wrapped early exit, its epilogue, a tail call's jump, or a leaf function
that links none), fp is still the caller's, and the missing return address is
taken first. On x86_64 it is read from the stack (`[sp]`, or `[sp + 8]` right
after `push %rbp`), accepted only when a call instruction ends at it. On aarch64
it is LR (x30), which the FIQ and IRQ handlers pass with the interrupted state,
accepted only when a `bl`/`blr` ends at it, that call lies in a different
function from pc (kallsyms), and the record at fp does not already hold it. The
receiver waits a
bounded time (`DIAG_CPUS_WAIT_SPINS`) and prints one block, then the thread
table:

```
[nmi] diag doorbell cpu=0 rip=<pc>
[diag] cpu backtraces round=<n> receiver=<cpu> cpus=<asked> answered=<n>
[diag] bt cpu=<n> pid=<pid> tid=<tid> pc=<pc> (<symbol>) sp=<sp> fp=<fp> flags=<flags> mode=<mode>
[diag] bt   [<i>] <return address> (<symbol>)
[diag] bt cpu=<n> no answer (offline, the diagnosis signal masked or held back)
[diag] cpu backtraces end
[diag] thread table (<source>)
...
```

`diag_dump_threads()` prints each live thread's state, block reason, what it
waits on and a backtrace, then the scheduler's event counters, as `[diag]`
lines. A line marked `[diag]!` is a scheduler anomaly: a READY thread on no run
queue, or a BLOCKED one with an unconsumed wake. One request is answered at a
time; a second one meanwhile prints only its `[nmi]` line. During a panic a
request is ignored: the CPU it reaches drains and ends the doorbell, prints
nothing and goes back to the panic, whose dump reports `diagnosis requests
ignored during the panic: <n>` (`kpanic_diag_request`). On x86_64 an NMI that
reaches the panicking CPU returns to its dump instead of stopping it as it stops
every other CPU (`kpanic_nmi`), and no round's signal is sent once a panic is in
progress (`arch_diag_signal_others`). `debug.kpanic_stop_test=3` raises a
request at the panicking CPU (`tests/test_kpanic_stop.py`). Everything takes no
lock and goes through the unlocked serial printers. The test harness sends the
request when a command stalls (doc 27); `debug.diag_spin_test=1` parks CPU 1 with
IRQs masked until a dump has captured it, which `tests/test_diag_dump.py` uses.

On x86_64 the diagnosis NMI shares the vector with the TLB shootdown signal and
kpanic's stop (doc 28, MM/TLB Safety Contract). `x86_nmi_handler` runs the
shootdown's service and accounting first, unchanged; outside a panic it then
answers an owed round whatever the NMI was, and accounts the NMI to a diagnosis
signal only when the shootdown did not take it (`diag_cpus_signal_take`). A
diagnosis NMI delivered as part of a shootdown's leaves its count outstanding
until the next foreign NMI on that CPU, which it takes; foreign NMIs reach only
CPU 0, which is asked only by a round another CPU opened.

A CPU answers from one handler at a time. On aarch64 the FIQ path runs with FIQs
masked, and the IRQ path, which takes the diagnosis SGI where it is Group 1 or
where a GICv2 acknowledges Group 0 on the IRQ path (AckCtl), masks them for the
answer, so a later round's SGI is not taken inside an answer still writing its
slot.

Limits: where Group 0 is the secure world's (two security states, or a GICv2's
Non-secure view; #382) the doorbell and the diagnosis SGI are Group 1 IRQs, the
kernel logs `as IRQ (Group 1 ...)`, and a CPU with IRQs masked is printed as not
answering. The doorbell is a QEMU hook: a real board has no second debug UART in
this role. An x86_64 CPU whose NMI the emulator holds back (QEMU TCG on an arm64
host, #796) answers late or not at all.

#### Host-side File/Line Decoding

`scripts/decode_kernel_panic.py` is the intended lightweight follow-up step
when the kernel panic already includes `rip=` / `ret=` addresses and symbol
names, but a developer wants source file and line information. The helper:

- reads a panic log from stdin or a file
- extracts panic `rip=` and backtrace `ret=` addresses
- runs `llvm-addr2line -e <kernel.elf> -f -C -p ...`
- prints a compact `cpuN frame[M] <addr> -> function at file:line` summary

This keeps the in-kernel panic path limited to frame-pointer walking plus a
small symbol table, while leaving DWARF-backed file/line lookup on the host.

Typical usage:

```sh
python3 scripts/decode_kernel_panic.py /path/to/panic.log
cat /path/to/panic.log | python3 scripts/decode_kernel_panic.py
python3 scripts/decode_kernel_panic.py --kernel /path/to/kernel.elf /path/to/panic.log
python3 scripts/decode_kernel_panic.py --addr2line /path/to/llvm-addr2line /path/to/panic.log
LLVM_ADDR2LINE=/path/to/llvm-addr2line python3 scripts/decode_kernel_panic.py /path/to/panic.log
```

Options and defaults:

- `input` is optional and defaults to `-`, which means read the panic log from
  stdin.
- `--kernel` overrides the ELF used for symbol and DWARF lookup. The default is
  `$WASMOS_KERNEL`, falling back to `out/default/kernel.elf`; pass `--kernel`
  for another tree.
- `--addr2line` overrides the host-side decoder binary. If it is not provided,
  the script first checks `LLVM_ADDR2LINE`, then looks for `llvm-addr2line`
  beside the `clang` recorded in the kernel's build directory
  (`buildgen-tools.json`), and then falls back to common local LLVM install
  paths such as Homebrew locations.

This is intended for post-mortem decoding after either the single-CPU panic
screen or the full multi-CPU serial panic dump has already captured return
addresses.

#### Framebuffer Panic Screen

`panic_render_screen()` renders a text-mode panic display via `framebuffer_panic_begin()` /
`framebuffer_panic_write()`:

```
KERNEL PANIC
CPU EXCEPTION <hex16>

err      <hex16>
rip      <hex16>
cs       <hex16>
rflags   <hex16>
cr2      <hex16>     (if #PF)
cr3      <hex16>
frame    <hex16>

pid      <decimal>
proc     <string>
stack_lo <hex16>
stack_hi <hex16>

ktext_lo <hex16>
ktext_hi <hex16>
fb_base  <hex16>    (if framebuffer present)
fb_size  <hex16>
fb_w/h   <w> x <h>
fb_strd  <n>

System halted.
```

Without a framebuffer the `fb_*` lines are one `framebuffer unavailable`. After
rendering, `kpanic()` prints the per-CPU dump and halts every CPU with interrupts
masked. There is no recovery path from a kernel panic.

---

### Page Fault and User Exception Handling

#### Page Fault Classification

`x86_page_fault_handler()` reads `CR2`, identifies the faulting process, and
classifies via `pf_classify_reason(error_code, cr2, from_user)`, the first match
in this order:

| Printed reason (`pf_reason_t`) | Condition                           |
|-----------------------|----------------------------------------------|
| `user_to_kernel`      | User-mode access outside `USER_VA_MIN`..`USER_VA_MAX` |
| `unmapped`            | Present bit clear                            |
| `exec_violation`      | NX (instruction-fetch) fault                 |
| `write_violation`     | Write to read-only page                      |
| `protection`          | Other protection fault                       |

Two kernel-mode faults are resolved first: a linear-memory window entry the
current root lacks is copied from the kernel root (`paging_sync_linmem_window`),
and a linear-memory page another CPU has just committed is retried. The handler then calls `mm_handle_page_fault()` to
demand-page the address. If that returns non-zero and
the fault came from user space:

```
[fault] user-pf pid=<n> reason=<name> err=<hex16> cr2=<hex16> rip=<hex16>
[cpu] user page fault terminate pid=<n> err=<hex16> cr2=<hex16>
```

The process is terminated with exit code `-11` and yielded. A kernel-mode fault
that nothing resolves logs `[cpu] page fault not handled` and panics.

#### User Exception Handling

`x86_user_exception_handler()` intercepts these vectors when they arrive from
ring 3: 0 (#DE), 1 (#DB), 4 (#OF), 6 (#UD), 7 (#NM), 12 (#SS), 13 (#GP), 17 (#AC).

```
[fault] user-exc pid=<n> vector=<decimal> rip=<hex16>
```

Process is terminated with exit code `-11`.

---

### Debug Hooks

#### `g_skip_wasm_boot`

Defined in `src/kernel/kernel_init_runtime.c`:

```c
static const uint8_t g_skip_wasm_boot = 0;
```

Set to `1` to bypass the full WASM boot chain: the init process starts nothing,
not even the process manager, and blocks on IPC. Useful for isolating kernel
bring-up from service startup.

#### `wasmos_debug_mark(tag)`

WASM host import (`"wasmos"/"debug_mark"`, signature `i(i)`), implemented in
`src/kernel/warp/link.cpp` as a stub that prints nothing and returns 0.
Callable from any WASM module:

```c
extern int32_t wasmos_debug_mark(int32_t tag)
    WASMOS_WASM_IMPORT("wasmos", "debug_mark");
```

#### `wasmos_kmap_dump()` and `wasmos_kmap_dump_all()`

WASM host imports callable from the CLI (`kmaps` / `kmaps all` commands):

```c
extern int32_t wasmos_kmap_dump(void)     WASMOS_WASM_IMPORT("wasmos", "kmap_dump");
extern int32_t wasmos_kmap_dump_all(void) WASMOS_WASM_IMPORT("wasmos", "kmap_dump_all");
```

`wasmos_kmap_dump()` dumps the calling process's user root kernel mappings to the
kernel log via `paging_dump_user_root_kernel_mappings()` and verifies that the
root has no low PML4 slot (user-to-kernel isolation check). It checks the
active root, which is the one the guest runs on. Returns 0, `WASMOS_ERR_KERNEL_LOW_SLOT_PRESENT`, or
`WASMOS_ERR_KERNEL_NO_CALLER`.

`wasmos_kmap_dump_all()` dumps every active process's context root, each under a
`[kmap] pid=... name=...` line, between `[kmap] contexts begin` and `[kmap]
contexts end count=<n>`. Returns 0, `WASMOS_ERR_KERNEL_NO_CONTEXT_DUMPED` when it
covered no process. It verifies no low slot: another process's active root is
not observable from the caller.

Both are unconditionally available, `WASMOS_TRACE` or not.

---

### Integration Test Framework

All integration tests use `scripts/qemu_test_framework.py` as a shared base; doc
27 is its reference.

#### `QemuSession`

A subprocess wrapper that starts QEMU, routes `stdin`/`stdout` via pipe, and
provides:

```python
session.send(line: str)               # write line to QEMU stdin
session.expect(needle: bytes) -> bool # scan serial output until needle found or timeout
session.force_stop()                  # send Ctrl-A x, QEMU's quit key
```

`expect` returns `False` on timeout (default 120 seconds, times
`WASMOS_TEST_TIMEOUT_SCALE`). The full accumulated
serial output is available in `session.buf` for post-run assertions.

#### Default QEMU Command

`build_qemu_cmd()` for x86_64:

```
qemu-system-x86_64
  -m 512M                                  (WASMOS_QEMU_MEMORY)
  -cpu max  [-accel kvm]  [-smp <n>]
  -serial mon:stdio
  -device virtio-serial-pci,id=klogbus,addr=0x1e        (kernel log to a file;
  -chardev file,id=klog,path=<syslog>                    or -serial file:<syslog>
  -device virtconsole,bus=klogbus.0,chardev=klog         with klog_port "com2")
  -drive if=pflash,format=raw,readonly=on,file=<OVMF_CODE>
  -nographic
  [-drive if=pflash,format=raw,file=<OVMF_VARS>]
  -drive format=raw,snapshot=on,file=fat:<esp_dir>      (read-only: no rw:)
  [-drive format=raw,snapshot=on,file=<user.img>]
  [-drive if=ide,index=2,media=disk,format=raw,snapshot=on,file=<wfs.img>]
  -netdev user,id=net0  -device virtio-net-pci,netdev=net0,id=nic0
  -device virtio-rng-pci
  -qmp unix:<socket>,server,wait=off
```

On aarch64 the machine, display and input devices come from the `ARCHES` entry
(`scripts/buildgen/toolchains.py`) and the three disks are virtio-blk devices at
fixed slots.

The `run-qemu*` targets (`scripts/system/BUILD.py`) export the paths the build
directory resolved: `WASMOS_OVMF_CODE`/`WASMOS_OVMF_VARS` (from
`out/<dir>/buildgen-tools.json`), `WASMOS_ESP` (`out/<dir>/esp`),
`WASMOS_KERNEL`, `WASMOS_USERFS_IMAGE`, `WASMOS_WFS_IMAGE`,
`WASMOS_WFS_VIRTIO_IMAGE`, `WASMOS_GAMES_IMAGE`, `WASMOS_QEMU_SMP_COUNT`,
`WASMOS_QEMU_MEMORY`, `WASMOS_ARCH` and `WASMOS_QEMU`. A script run outside a
target falls back to `out/default` (its ESP, and the OVMF paths in its
`buildgen-tools.json`) and fails when no firmware is found.

Every session boots the shared ESP, which holds only the bootstrap set and
mounts read-only at `/boot`; a session with `kernel_options` boots a private
copy whose `kernel.cmdline` carries them
([Python Test Framework](27-python-test-framework.md), "The ESP").

---

### Test Targets

Tests must NOT be run in parallel — the targets of one build directory share
its `out/<dir>/esp` artifacts. All targets are run as `ninja -C out/<dir> <target>`.

| Ninja target                       | Script                                        | Pass condition                                            |
|------------------------------------|-----------------------------------------------|-----------------------------------------------------------|
| `run-qemu-test`                    | `qemu_halt_test.py`                           | early boot line within 20 s, `[calculator] ready` (when installed), net-stack startup lines, `wamos>` prompt, and `halt` powers QEMU off |
| `run-qemu-bringup-test`            | `qemu_bringup_test.py`                        | the marker `[test] preempt ok` appears                    |
| `run-qemu-cli-test`                | `run_unittest_suite.py --start-dir tests`     | every `tests/test_*.py` passes, or one battery with `WASMOS_TEST_BATTERY` |
| `run-qemu-sched-stress-test`       | `qemu_sched_stress_test.py`                   | SMP scheduler stress; needs `WASMOS_SCHED_SMP_STRESS=y`   |
| `run-qemu-ring3-check`             | `qemu_ring3_halt_test.py`                     | All ring3 markers appear in order (see below)             |
| `run-qemu-ring3-threading-check`   | `qemu_ring3_halt_test.py --require-threading` | Ring3 markers + threading markers                         |
| `run-qemu-ring3-fault-storm-check` | `qemu_ring3_fault_storm_test.py`              | Fault-storm markers + ud/gp count ≥ 2 each; up to 3 tries |
| `run-qemu-ring3-test`              | wrapper                                       | ring3-check in the `out/<dir>/ring3` tree                 |
| `run-qemu-ring3-threading-test`    | wrapper                                       | ring3-threading-check in `out/<dir>/ring3-threading`      |
| `run-qemu-ring3-fault-storm-test`  | wrapper                                       | fault-storm-check in `out/<dir>/ring3-fault-storm`        |
| `run-qemu-ui-test`                 | `qemu_ui_test.py`                             | `wamos>` prompt appears with a display backend attached   |
| `strict-ring3`                     | wrapper                                       | run-qemu-test + run-qemu-ring3-test                       |

The `*-check` targets assert markers only a ring-3 test configuration emits
(`WASMOS_RING3_SMOKE`, `WASMOS_PM_TEST_HOOKS`). The `*-test` wrappers configure
a test tree beside the current one (`configure --reseed` from
`configs/wasmos_defconfig` with `--set WASMOS_RING3_SMOKE=y`, `WASMOS_PM_TEST_HOOKS=y`, the current architecture,
`WASMOS_TRACE` and `WASMOS_TLS_CA_BUNDLE_FETCH`, no SoundFont, and
`WASMOS_RING3_THREAD_LIFECYCLE_SMOKE=y` for the threading tree) and run the
matching check there.

#### Ring3 Halt Test Markers

`qemu_ring3_halt_test.py` asserts that each of these appears before `halt`, in any
order:

```
[kernel] kmain
native-call-smoke: ipc-call ok
[test] ring3 native abi ok
[test] ring3 native gettid ok
[test] ring3 native api syscalls ok
[test] ring3 thread exit syscall ok
[test] ring3 thread create syscall ok
[test] ring3 thread join syscall ok
[test] ring3 thread join self deny ok
[test] ring3 thread detach syscall ok
[test] ring3 thread detach invalid deny ok
[test] ring3 ipc syscall deny ok
[test] ring3 ipc syscall arg width deny ok
[test] ring3 ipc syscall control deny ok
[test] ring3 ipc syscall ok
[test] ring3 ipc call deny ok
[test] ring3 ipc call err rdx zero ok
[test] ring3 ipc call perm deny ok
[test] ring3 ipc call control deny ok
[test] ring3 ipc call ok
[test] ring3 ipc call correlate ok
[test] ring3 ipc call source auth ok
[test] pm wait reply owner deny ok
[test] pm kill owner deny ok
[test] pm status owner deny ok
[test] pm spawn owner deny ok
[test] ring3 yield syscall ok
[test] ring3 thread yield syscall ok
[test] ring3 syscall ok
[test] ring3 preempt stress ok
```

The fault probes follow, by architecture:

```
[fault] user-pf pid=                 (x86_64)
reason=user_to_kernel                (x86_64)
reason=write_violation               (x86_64)
[test] ring3 fault isolate ok
[test] ring3 fault write|exec|ud|gp|ac reason ok   (x86_64 also de, db, of, nm, ss;
                                                    aarch64 also bp)
[test] ring3 fault exit status ok    (and per fault: write exit status ok, ...)
```

`--require-threading` adds `[kernel] ring3 threading pid=`, `[test] ring3 thread
detach join deny ok`, `[test] ring3 thread start record ok` and `[test] threading
wait kill wake ok`.

#### Fault Storm Markers

`qemu_ring3_fault_storm_test.py` requires:
- Required: `[test] ring3 fault bp exit status ok`, `[test] ring3 containment liveness ok`,
  `[test] ring3 mixed stress ok`, `[test] ring3 watchdog clean ok`, `[test] sched progress ok`
- Count: `[test] ring3 fault ud reason ok` ≥ 2 and `[test] ring3 fault gp reason ok` ≥ 2
- Forbidden: `[test] ring3 mixed stress spawn failed`, `[test] ring3 mixed stress exit status mismatch`,
  `[test] ring3 mixed stress reap failed`, `[test] ring3 containment liveness mismatch`,
  `[test] ring3 watchdog clean mismatch`, `[watchdog] trap frame invalid cs=`
- Retries: up to 3 attempts before failure

#### Pre-Commit Gate

Per `AGENTS.md`, always run before staging changes that affect runtime behavior:

```
ninja -C out/<dir> run-qemu-test
```

For ring-3 changes, also run:
```
ninja -C out/<dir> run-qemu-ring3-test
```

Documentation-only changes (no runtime behavior change) do not require test execution.
