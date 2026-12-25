.section .text

# ISR stubs. Exception stubs either panic or hand control to a fault handler
# that may resume the faulting context; IRQ stubs save the register set and
# delegate to C.
#
# Register-frame contract shared with the C side (irq_frame_t in the x86_64
# arch_context.h under include/arch, x86_exception_panic_common in
# cpu_x86_64.c). PUSH_REGS leaves 15 quadwords
# directly below the CPU-pushed frame: r15 at +0 rising to rax at +112. The CPU
# frame therefore starts at +120 and is, in long mode, always five slots wide —
# rip, cs, rflags, rsp, ss — preceded by an error code for the vectors that push
# one. Stubs for vectors without an architectural error code push a zero in its
# place when the C handler expects the error-code form.
#
# Consequences the offsets below depend on: irq_frame_t maps the no-error-code
# layout (rip at +120, user_rsp at +144), the #PF stub reads its error code at
# +120, and a syscall result is stored into the saved rax slot at +112.

.extern x86_exception_panic
.extern x86_exception_panic_frame
.extern x86_page_fault_handler
.extern x86_user_exception_handler
.extern syscall_dispatch
.extern x86_irq_handler
.extern x86_timer_irq_handler
.extern x86_irq_iret_corrupt
.extern process_preempt_trampoline
.extern g_irq0_ist_stack
.extern g_irq0_ist_canary
.extern x86_irq_ist_corrupt

# Kernel code selector used when the timer preempt path rewrites a CPL3 IRET
# frame to return through a ring0 scheduler trampoline.
#define KERNEL_CS_SELECTOR 0x08

# Offset of cpu_local_t.arch.user_fp_state, read through %gs by USER_FP_SAVE
# and USER_FP_RESTORE; cpu_x86_64.c asserts it.
.set CPU_LOCAL_USER_FP_OFFSET, 16

# PUSH_REGS / POP_REGS - save and restore the 15 general-purpose registers in
# the order the C side expects (rax pushed first so it lands highest, r15 last so
# it sits at %rsp+0). They must be paired: POP_REGS assumes %rsp is exactly where
# the matching PUSH_REGS left it, so any scratch area opened in between has to be
# released first. Neither touches flags-visible state beyond the pushes.
.macro PUSH_REGS
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
.endm

.macro POP_REGS
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
.endm

# Call a C function with the 16-byte stack alignment the SysV ABI requires at a
# call site; an interrupt can be taken at any alignment. The unaligned %rsp is
# saved in the 16-byte scratch area and put back afterwards, so the frame the
# stub built is left exactly as it was.
.macro CALL_C_ALIGNED target
    movq %rsp, %rax
    andq $-16, %rsp
    subq $16, %rsp
    movq %rax, 8(%rsp)
    call \target
    movq 8(%rsp), %rsp
.endm

# USER_FP_SAVE / USER_FP_RESTORE - the x87/SSE state of interrupted ring-3
# code across the C handler of every stub that can return to ring 3: the
# timer, device IRQ, MSI, NMI, #PF and int 0x80. cs_off is the offset of
# the CPU-pushed CS from %rsp once PUSH_REGS has run. Only an entry from ring 3
# (CS.RPL 3) is handled: the state goes to the FXSAVE64 image
# cpu_local_t.arch.user_fp_state points at, the dispatched thread's
# process_context_t.fp_state (cpu_set_user_fp_area; 16-byte aligned, as
# FXSAVE64 requires). An entry from ring 0 saves nothing.
#
# USER_FP_RESTORE tests the CS that iretq will use: a frame the handler
# redirected into the kernel (the preemption rewrite) restores nothing,
# because the context switch loads fp_state when it resumes the thread in
# ring 3. Both clobber %rax, which PUSH_REGS has saved.
.macro USER_FP_SAVE cs_off
    testb $3, \cs_off(%rsp)
    jz .Luser_fp_save_done\@
    movq %gs:CPU_LOCAL_USER_FP_OFFSET, %rax
    testq %rax, %rax
    jz .Luser_fp_save_done\@
    fxsave64 (%rax)
.Luser_fp_save_done\@:
.endm

.macro USER_FP_RESTORE cs_off
    testb $3, \cs_off(%rsp)
    jz .Luser_fp_restore_done\@
    movq %gs:CPU_LOCAL_USER_FP_OFFSET, %rax
    testq %rax, %rax
    jz .Luser_fp_restore_done\@
    fxrstor64 (%rax)
.Luser_fp_restore_done\@:
.endm

# NMI handler (vector 2), used by kpanic() to stop this CPU and snapshot its
# context. Saves all GPRs so x86_nmi_handler can read rbp (for a backtrace) and
# the iret frame (rip/cs/rflags/rsp). In the panic case x86_nmi_handler never
# returns (it halts this CPU); for an unexpected NMI it returns and this iretqs.
# TODO(#968): an NMI taken in a stub entered from ring 3, before its
# USER_FP_SAVE or after its USER_FP_RESTORE, sees CS=0x08 and saves nothing,
# so SSE code in x86_nmi_handler can change the ring-3 thread's XMM registers.
.extern x86_nmi_handler
.global isr_nmi
isr_nmi:
    PUSH_REGS
    USER_FP_SAVE 128
    movq %rsp, %rdi          # arg0 = pointer to saved register frame
    CALL_C_ALIGNED x86_nmi_handler
    USER_FP_RESTORE 128
    POP_REGS
    iretq

# Catch-all exception stubs: no recovery, straight to the panic dump. Only the
# vectors with a dedicated kernel-side handler (#PF and the user-fault vectors)
# get their own stub below.
#
# DECL_EXC / DECL_EXC_ERR define isr_exception_<num> for one vector: entered by
# the CPU with the architectural frame on whichever stack the IDT gate selects,
# the stub saves the register block and calls
# x86_exception_panic_frame(vector, frame), which reads the error-code form
# (+120 = err). DECL_EXC_ERR is for the vectors whose CPU frame carries an error
# code (8, 10, 11, 21, 29, 30; Intel SDM Vol. 3A, Table 6-1); DECL_EXC pushes a
# zero in its place for every other vector. Neither returns or re-enables
# interrupts; the cli/hlt loop only catches an unexpected return from the panic
# path.
#
# Every stub, these and the hand-written ones below, calls
# x86_exception_panic_frame through CALL_C_ALIGNED: the CPU frame (with or
# without an error code, plus any zero slot) and PUSH_REGS leave %rsp at an
# alignment that depends on the stub, and the SysV ABI wants it 16-byte aligned
# at the call.
.macro DECL_EXC num
.global isr_exception_\num
isr_exception_\num:
    pushq $0
    PUSH_REGS
    movq %rsp, %rsi
    mov $\num, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
.endm

.macro DECL_EXC_ERR num
.global isr_exception_\num
isr_exception_\num:
    PUSH_REGS
    movq %rsp, %rsi
    mov $\num, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
.endm

# Vectors a ring-3 process can raise on itself (0 #DE, 1 #DB, 4 #OF, 6 #UD,
# 7 #NM, 12 #SS, 13 #GP, 17 #AC) get a hand-written stub instead of DECL_EXC.
# Each calls x86_user_exception_handler(vector, frame) first: a zero return means
# the fault was attributed to a user process, which the handler has already
# terminated, so the stub pops the error-code slot and iretqs into whatever the
# scheduler chose; a non-zero return means the fault was not user-attributable
# and the stub falls through to the same panic-and-halt path as DECL_EXC.
#
# The vectors that push no architectural error code (0, 1, 4, 6, 7) prepend a
# zero so the frame the C side reads has the error-code shape; 12, 13 and 17
# arrive with a real error code and push nothing. Either way the stub removes
# exactly 8 bytes before iretq.
.global isr_exception_0
isr_exception_0:
    pushq $0
    mov %rsp, %rsi
    mov $0, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $0, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq

.global isr_exception_1
isr_exception_1:
    pushq $0
    mov %rsp, %rsi
    mov $1, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $1, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq

DECL_EXC 2

# #BP (int3) is unconditionally fatal here: there is no debugger to hand it to,
# so the stub pushes the missing error-code slot and panics like DECL_EXC.
.global isr_exception_3
isr_exception_3:
    pushq $0
    PUSH_REGS
    mov %rsp, %rsi
    mov $3, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b

 .global isr_exception_4
isr_exception_4:
    pushq $0
    mov %rsp, %rsi
    mov $4, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $4, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq
DECL_EXC 5

.global isr_exception_6
isr_exception_6:
    pushq $0
    mov %rsp, %rsi
    mov $6, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $6, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq

 .global isr_exception_7
isr_exception_7:
    pushq $0
    mov %rsp, %rsi
    mov $7, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $7, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq
DECL_EXC_ERR 8
DECL_EXC 9
DECL_EXC_ERR 10
DECL_EXC_ERR 11
 .global isr_exception_12
isr_exception_12:
    mov %rsp, %rsi
    mov $12, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $12, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq

.global isr_exception_13
isr_exception_13:
    mov %rsp, %rsi
    mov $13, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $13, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq

.global isr_exception_14
isr_exception_14:
    # #PF is the only exception whose handler can return to the faulting
    # instruction (page mapped on demand, or a stale-TLB retry), so the full
    # register set, x87/SSE state included, is saved and restored around the
    # call. arg0 = error code,
    # arg1 = the CPU frame it heads.
    PUSH_REGS
    USER_FP_SAVE 136
    mov 120(%rsp), %rdi
    leaq 120(%rsp), %rsi
    subq $8, %rsp
    call x86_page_fault_handler
    addq $8, %rsp
    test %eax, %eax
    jz 2f
    movq %rsp, %rsi
    mov $14, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
2:
    USER_FP_RESTORE 136
    POP_REGS
    add $8, %rsp
    iretq

DECL_EXC 15
DECL_EXC 16
 .global isr_exception_17
isr_exception_17:
    mov %rsp, %rsi
    mov $17, %rdi
    call x86_user_exception_handler
    test %eax, %eax
    jz 2f
    PUSH_REGS
    mov %rsp, %rsi
    mov $17, %rdi
    CALL_C_ALIGNED x86_exception_panic_frame
1:
    cli
    hlt
    jmp 1b
2:
    add $8, %rsp
    iretq
DECL_EXC 18
DECL_EXC 19
DECL_EXC 20
DECL_EXC_ERR 21
DECL_EXC 22
DECL_EXC 23
DECL_EXC 24
DECL_EXC 25
DECL_EXC 26
DECL_EXC 27
DECL_EXC 28
DECL_EXC_ERR 29
DECL_EXC_ERR 30
DECL_EXC 31

# IRQ0 drives timer preemption, so its C handler is allowed to rewrite the IRET
# frame in place — and a handler bug there returns the CPU to an arbitrary
# address. The stub therefore brackets the call with two checks:
#
#  1. IST overflow: this vector runs on IST1, and the lowest quadword of the
#     BSP's IST1 stack holds g_irq0_ist_canary. A mismatch means the stack grew
#     down into its own guard word. Every CPU compares that one array, so an AP
#     with its own IST1 stack (smp.c) is not covered.
#  2. IRET-frame integrity: a 48-byte scratch area below the register block holds
#     two guard words (+0, +8) followed by copies of the entering rip/cs/rflags
#     (+16, +24, +32). After the call the copies are compared against the live
#     frame (rip at +168, cs at +176, rflags at +184 once the scratch is
#     subtracted). The only sanctioned divergence is the preemption rewrite:
#     rip -> process_preempt_trampoline with cs -> KERNEL_CS_SELECTOR. RFLAGS must
#     be unchanged; the matching ss/rsp rewrite is not checked here.
#
# Either check failing is fatal: the stub reports and halts rather than iretq to
# an unverified frame.
#
# An entry from ring 3 also saves the thread's x87/SSE state into its
# process_context_t.fp_state before the handler runs, and loads it back on a
# return to ring 3 (USER_FP_SAVE / USER_FP_RESTORE), so a preempted thread
# resumes with the state it was interrupted in (doc 08, "FP/SIMD state").
.global isr_irq_0
isr_irq_0:
    PUSH_REGS
    movq g_irq0_ist_canary(%rip), %rax
    cmpq %rax, g_irq0_ist_stack(%rip)
    jne 3f
    USER_FP_SAVE 128
    subq $48, %rsp
    movabs $0xC0FFEE0DD15EA5E, %rax
    movq %rax, (%rsp)
    movq %rax, 8(%rsp)
    movq 168(%rsp), %rax
    movq %rax, 16(%rsp)
    movq 176(%rsp), %rax
    movq %rax, 24(%rsp)
    movq 184(%rsp), %rax
    movq %rax, 32(%rsp)
    leaq 48(%rsp), %rdi
    CALL_C_ALIGNED x86_timer_irq_handler
    movabs $0xC0FFEE0DD15EA5E, %rax
    cmpq %rax, (%rsp)
    jne 1f
    cmpq %rax, 8(%rsp)
    jne 1f
    movq 16(%rsp), %rax
    cmpq %rax, 168(%rsp)
    je 0f
    movq 168(%rsp), %rax
    leaq process_preempt_trampoline(%rip), %rcx
    cmpq %rcx, %rax
    jne 1f
0:
    movq 24(%rsp), %rax
    cmpq %rax, 176(%rsp)
    je 5f
    cmpq $KERNEL_CS_SELECTOR, 176(%rsp)
    jne 1f
5:
    movq 32(%rsp), %rax
    cmpq %rax, 184(%rsp)
    jne 1f
    addq $48, %rsp
    USER_FP_RESTORE 128
    POP_REGS
    iretq
1:
    leaq 16(%rsp), %rdi
    leaq 168(%rsp), %rsi
    call x86_irq_iret_corrupt
2:
    cli
    hlt
    jmp 2b
3:
    call x86_irq_ist_corrupt
4:
    cli
    hlt
    jmp 4b

# DECL_IRQ defines isr_irq_<num> for device IRQ lines 1-15 (vectors 33-47).
# Entry: CPU-pushed frame with no error code, on the current stack (these gates
# use no IST). The stub saves all GPRs, calls x86_irq_handler(vector) — which
# does the masking, IPC dispatch and EOI — restores them and iretqs to the
# interrupted context unchanged. Unlike isr_irq_0 the handler receives no
# pointer to the frame, so there is no preemption rewrite and nothing to verify.
.macro DECL_IRQ num vec
.global isr_irq_\num
isr_irq_\num:
    PUSH_REGS
    USER_FP_SAVE 128
    mov $\vec, %rdi
    CALL_C_ALIGNED x86_irq_handler
    USER_FP_RESTORE 128
    POP_REGS
    iretq
.endm

/*
 * MSI vectors (48-63). Identical prologue to DECL_IRQ, but they land in
 * x86_msi_handler: a message-signalled interrupt is edge-triggered and owned by
 * exactly one endpoint, so there is no line to mask and no driver ack gating
 * re-arm — the handler's whole epilogue is the LAPIC EOI.
 */
.macro DECL_MSI num vec
.global isr_msi_\num
isr_msi_\num:
    PUSH_REGS
    USER_FP_SAVE 128
    mov $\vec, %rdi
    CALL_C_ALIGNED x86_msi_handler
    USER_FP_RESTORE 128
    POP_REGS
    iretq
.endm

DECL_IRQ 1 33
DECL_IRQ 2 34
DECL_IRQ 3 35
DECL_IRQ 4 36
DECL_IRQ 5 37
DECL_IRQ 6 38
DECL_IRQ 7 39
DECL_IRQ 8 40
DECL_IRQ 9 41
DECL_IRQ 10 42
DECL_IRQ 11 43
DECL_IRQ 12 44
DECL_IRQ 13 45
DECL_IRQ 14 46
DECL_IRQ 15 47

DECL_MSI 0 48
DECL_MSI 1 49
DECL_MSI 2 50
DECL_MSI 3 51
DECL_MSI 4 52
DECL_MSI 5 53
DECL_MSI 6 54
DECL_MSI 7 55
DECL_MSI 8 56
DECL_MSI 9 57
DECL_MSI 10 58
DECL_MSI 11 59
DECL_MSI 12 60
DECL_MSI 13 61
DECL_MSI 14 62
DECL_MSI 15 63

/*
 * LAPIC spurious interrupt handler (vector 255).
 * The Intel SDM states that the processor does not latch a spurious
 * interrupt so no EOI is required — simply return from interrupt.
 */
.global isr_lapic_spurious
isr_lapic_spurious:
    iretq

.global isr_syscall_128
isr_syscall_128:
    # Syscall boundary (int 0x80). The C handler receives a pointer to the
    # saved register frame and returns the syscall result in RAX. Every
    # general-purpose register but RAX comes back as it was, and so does the
    # x87/SSE state (USER_FP_SAVE / USER_FP_RESTORE), blocking or not: a call
    # that blocks returns here once its thread is dispatched again, and
    # dispatch points %gs:user_fp_state at that thread's image. WARP_RETURN
    # leaves by a longjmp and never reaches the restore.
    PUSH_REGS
    USER_FP_SAVE 128
    mov %rsp, %rdi
    CALL_C_ALIGNED syscall_dispatch
    movq %rax, 112(%rsp)
    USER_FP_RESTORE 128
    POP_REGS
    iretq

# Stub address tables consumed by cpu_x86_64.c when it builds the IDT. Each is a
# dense array of quadword code addresses indexed from zero, so entry i belongs to
# exception vector i, to IRQ line i (vector IRQ_VECTOR_BASE + i) and to MSI index
# i (vector MSI_VECTOR_BASE + i) respectively. The addresses are link-time
# lower-half values; x86_kernel_handler_addr() rebases them before they go into a
# gate descriptor. Array lengths are implicit — the installer loops over
# EXCEPTION_COUNT, IRQ_COUNT and MSI_VECTOR_COUNT, so adding a stub here without
# raising the matching count leaves it uninstalled, and the reverse reads past
# the end.
.global x86_exception_stub_table
x86_exception_stub_table:
    .quad isr_exception_0
    .quad isr_exception_1
    .quad isr_exception_2
    .quad isr_exception_3
    .quad isr_exception_4
    .quad isr_exception_5
    .quad isr_exception_6
    .quad isr_exception_7
    .quad isr_exception_8
    .quad isr_exception_9
    .quad isr_exception_10
    .quad isr_exception_11
    .quad isr_exception_12
    .quad isr_exception_13
    .quad isr_exception_14
    .quad isr_exception_15
    .quad isr_exception_16
    .quad isr_exception_17
    .quad isr_exception_18
    .quad isr_exception_19
    .quad isr_exception_20
    .quad isr_exception_21
    .quad isr_exception_22
    .quad isr_exception_23
    .quad isr_exception_24
    .quad isr_exception_25
    .quad isr_exception_26
    .quad isr_exception_27
    .quad isr_exception_28
    .quad isr_exception_29
    .quad isr_exception_30
    .quad isr_exception_31

.global x86_irq_stub_table
x86_irq_stub_table:
    .quad isr_irq_0
    .quad isr_irq_1
    .quad isr_irq_2
    .quad isr_irq_3
    .quad isr_irq_4
    .quad isr_irq_5
    .quad isr_irq_6
    .quad isr_irq_7
    .quad isr_irq_8
    .quad isr_irq_9
    .quad isr_irq_10
    .quad isr_irq_11
    .quad isr_irq_12
    .quad isr_irq_13
    .quad isr_irq_14
    .quad isr_irq_15

.global x86_msi_stub_table
x86_msi_stub_table:
    .quad isr_msi_0
    .quad isr_msi_1
    .quad isr_msi_2
    .quad isr_msi_3
    .quad isr_msi_4
    .quad isr_msi_5
    .quad isr_msi_6
    .quad isr_msi_7
    .quad isr_msi_8
    .quad isr_msi_9
    .quad isr_msi_10
    .quad isr_msi_11
    .quad isr_msi_12
    .quad isr_msi_13
    .quad isr_msi_14
    .quad isr_msi_15
