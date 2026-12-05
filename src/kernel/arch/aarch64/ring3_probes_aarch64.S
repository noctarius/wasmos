/* ring3_probes_aarch64.S - A64 code for the ring-3 test suite's EL0 processes.
 *
 * Each blob between a _start and an _end label is copied into a probe
 * process's linear region and entered at EL0 (kernel_ring3_smoke_runtime.c,
 * kernel_ring3_probe_runtime.c). The code is position-independent: everything
 * it reads is PC-relative, from the blob itself. Syscalls follow the aarch64
 * convention of arch_context.h: number in x8, arguments in x0..x5, results in
 * x0 and x1, every other register preserved.
 *
 * Syscall numbers (include/syscall.h): 1 GETPID, 2 EXIT, 3 YIELD, 5 IPC_NOTIFY,
 * 6 IPC_CALL.
 */

    .section .rodata.ring3_probes, "a"
    .balign 4

/* The IPC smoke process, the A64 counterpart of the x86_64 blob in
 * kernel_ring3_smoke_runtime.c, with the same calls in the same order:
 * four ipc_notify (endpoint all-ones, a 64-bit id, the process's own
 * notification endpoint, a kernel-owned one), six ipc_call (an invalid
 * destination, a kernel-owned one, the process manager, then three to the echo
 * endpoint), a yield, 16384 getpid calls to be preempted inside the gate, and
 * exit(0). syscall.c recognises the process by its "ring3-smoke" name and
 * judges each outcome; the message types and arguments are protocol with it --
 * 0x9ABC and 0x9ABD in particular select its stale/forged-reply injections.
 *
 * The endpoint ids exist only at spawn time: the kernel patches them into the
 * table at ring3_smoke_a64_endpoints, five words in the order
 * notify, notify-control, call-denied, call-control, echo. */
    .global ring3_smoke_a64_start
    .global ring3_smoke_a64_endpoints
    .global ring3_smoke_a64_end
ring3_smoke_a64_start:
    /* x3..x5 are the IPC_CALL arguments the blob never sets; zero them once, so
     * every call passes 32-bit-clean values there. */
    mov x3, xzr
    mov x4, xzr
    mov x5, xzr

    mov x8, #5
    mov w0, #0xFFFFFFFF
    svc #0
    mov x8, #5
    movz x0, #1, lsl #32
    svc #0
    mov x8, #5
    ldr w0, 1f
    svc #0
    mov x8, #5
    ldr w0, 2f
    svc #0

    mov x8, #6
    mov w0, #0xFFFFFFFF
    movz w1, #0x4321
    ldr w2, =0xCAFEBABE
    svc #0
    mov x8, #6
    ldr w0, 3f
    movz w1, #0x2255
    movz w2, #0xABCD
    svc #0
    mov x8, #6
    ldr w0, 4f
    movz w1, #0x6656
    movz w2, #0xDEC0
    svc #0
    mov x8, #6
    ldr w0, 5f
    movz w1, #0x5678
    ldr w2, =0xDEADBEEF
    svc #0
    mov x8, #6
    ldr w0, 5f
    movz w1, #0x9ABC
    ldr w2, =0x12345678
    svc #0
    mov x8, #6
    ldr w0, 5f
    movz w1, #0x9ABD
    ldr w2, =0x0BADF00D
    svc #0

    mov x8, #3
    svc #0
    mov x9, #0x4000
6:
    mov x8, #1
    svc #0
    subs x9, x9, #1
    b.ne 6b
    mov x0, xzr
    mov x8, #2
    svc #0
7:
    b 7b
    .ltorg
    .balign 4
ring3_smoke_a64_endpoints:
1:  .word 0
2:  .word 0
3:  .word 0
4:  .word 0
5:  .word 0
ring3_smoke_a64_end:

/* Fault probes. Each makes one getpid call -- the proof that it ran at EL0 --
 * and then raises one synchronous exception class, which the kernel must answer
 * by ending the process (terminate_el0, exit status -11). A `b .` follows, so a
 * probe the kernel failed to stop spins at EL0 instead of running off its page.
 * Their names, and the x86_64 classes they stand in for, are set where they are
 * spawned (kernel_ring3_probe_runtime.c). */
.macro PROBE_PROLOGUE
    mov x8, #1
    svc #0
.endm

/* A load from the kernel half of the address space (TTBR1): a data abort. */
    .global ring3_fault_a64_read_start
    .global ring3_fault_a64_read_end
ring3_fault_a64_read_start:
    PROBE_PROLOGUE
    ldr x0, =0xFFFFFF8000000000
    ldr x1, [x0]
8:  b 8b
    .ltorg
ring3_fault_a64_read_end:

/* A store to the probe's own code page, mapped read+execute: a permission
 * fault on write. */
    .global ring3_fault_a64_write_start
    .global ring3_fault_a64_write_end
ring3_fault_a64_write_start:
    PROBE_PROLOGUE
    adr x0, .
    str x1, [x0]
9:  b 9b
ring3_fault_a64_write_end:

/* A branch into the stack, mapped non-executable: an instruction abort. */
    .global ring3_fault_a64_exec_start
    .global ring3_fault_a64_exec_end
ring3_fault_a64_exec_start:
    PROBE_PROLOGUE
    mov x0, sp
    br x0
10: b 10b
ring3_fault_a64_exec_end:

/* An undefined instruction: EC 0x00. */
    .global ring3_fault_a64_udf_start
    .global ring3_fault_a64_udf_end
ring3_fault_a64_udf_start:
    PROBE_PROLOGUE
    udf #0
11: b 11b
ring3_fault_a64_udf_end:

/* A write to PSTATE.DAIF, which SCTLR_EL1.UMA = 0 reserves to EL1: trapped as
 * EC 0x18, the privilege violation x86_64's #GP probe raises with cli. */
    .global ring3_fault_a64_daif_start
    .global ring3_fault_a64_daif_end
ring3_fault_a64_daif_start:
    PROBE_PROLOGUE
    msr daifset, #3
12: b 12b
ring3_fault_a64_daif_end:

/* A software breakpoint: EC 0x3C. */
    .global ring3_fault_a64_brk_start
    .global ring3_fault_a64_brk_end
ring3_fault_a64_brk_start:
    PROBE_PROLOGUE
    brk #0
13: b 13b
ring3_fault_a64_brk_end:

/* A branch to a misaligned PC: EC 0x22 on the fetch, aarch64's alignment
 * fault that every implementation raises (an unaligned data access does not
 * fault deterministically under QEMU's TCG or HVF). */
    .global ring3_fault_a64_pcalign_start
    .global ring3_fault_a64_pcalign_end
ring3_fault_a64_pcalign_start:
    PROBE_PROLOGUE
    adr x0, 14f
    add x0, x0, #2
    br x0
14: b 14b
ring3_fault_a64_pcalign_end:
