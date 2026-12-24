.section .text
.global context_switch
.global context_switch_to
# Byte offset of cpu_local_t.in_context_switch, reached through GS (the per-CPU
# base), so each CPU tracks its own save/restore window. cpu_local.h static-asserts the
# value; if that assert fires this .set is what has to change.
.set CPU_LOCAL_IN_CTX_SW_OFFSET, 13
.extern g_in_scheduler
.extern cpu_local_sched_ctx
.extern g_ctxsw_last_out_ctx
.extern g_ctxsw_last_out_rip
.extern g_ctxsw_last_out_rsp
.extern g_ctxsw_last_out_rflags
.extern g_ctxsw_last_in_ctx
.extern g_ctxsw_last_in_rip
.extern g_ctxsw_last_in_rsp
.extern g_ctxsw_last_in_rflags
.extern g_ctx_watch_ctx
.extern g_ctx_watch_last_ctx
.extern g_ctx_watch_last_rip
.extern g_ctx_watch_last_rsp
.extern g_ctx_watch_last_rflags
.extern g_ctx_watch_hits
.extern g_ctx_watch_reason
.extern g_ctx_restore_ctx
.extern g_ctx_restore_rip
.extern g_ctx_restore_rsp
.extern g_ctx_restore_rflags
.extern g_current_pml4_phys

#define KERNEL_HIGHER_HALF_BASE 0xFFFFFFFF80000000

# The context switch path stores and restores the full general-purpose register
# set plus RIP/RSP/RFLAGS. It also carries CS/SS/user-RSP metadata so ring3
# contexts can resume via iretq while ring0 contexts keep the ret fast path.
#
# Every displacement below indexes process_context_t (defined in the x86_64
# arch_context.h under include/arch), which pins the layout with
# _Static_asserts: r15 at 0 through rax at 112, then rsp 120,
# rip 128, rflags 136, cs 144, ss 152, user_rsp 160, root_table 168,
# fp_state 176 (a 16-byte-aligned FXSAVE64 image).
#
# A ring-3 context is resumed with its x87/SSE state FXRSTORed from fp_state
# immediately before the iretq; a ring-0 context resumes with whatever vector
# state the kernel left, which the SysV ABI makes dead across the call that
# saved it.
.set CTX_FP_STATE, 176

# context_switch(process_context_t *out, process_context_t *in)
#
# Entry: rdi = outgoing context to save into, rsi = incoming context to restore.
# Either pointer may be a lower-half physical alias; a non-negative value is
# rebased onto KERNEL_HIGHER_HALF_BASE before it is dereferenced. Runs on the
# caller's kernel stack with the caller's CR3.
# Exit: returns to the *incoming* context, not to the caller. The call returns
# normally only later, when some other switch restores the context saved here;
# at that point every general-purpose register and RFLAGS hold the values they
# had on entry, because the restore replays the block saved below.
# Loads the incoming context's root_table into CR3, so the caller must not hold
# a pointer into an address space that the incoming context does not map.
# Sets cpu_local_t.in_context_switch through GS for the duration of the
# save/restore window, so a fault handler can tell a genuinely corrupt context
# from one mid-switch; it is cleared on every exit path, including the ret at
# label 1 taken when this context is resumed.
context_switch:
    # Mark the transition so debug code can distinguish genuine process state
    # corruption from an in-flight save/restore sequence.
    movb $1, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    movq %rdi, g_ctxsw_last_out_ctx(%rip)
    movq %rsi, g_ctxsw_last_in_ctx(%rip)
    movq g_ctx_watch_ctx(%rip), %rax
    cmpq %rax, %rdi
    jne 0f
    movq %rdi, g_ctx_watch_last_ctx(%rip)
    movq %rsp, g_ctx_watch_last_rsp(%rip)
    leaq 1f(%rip), %rax
    movq %rax, g_ctx_watch_last_rip(%rip)
    pushfq
    popq %rax
    movq %rax, g_ctx_watch_last_rflags(%rip)
    movq $1, g_ctx_watch_reason(%rip)
    incq g_ctx_watch_hits(%rip)
0:
    # Save the outgoing context first. RIP is synthesized from a local label so
    # resuming the old context returns just after the switch call.
    movq %r15, 0(%rdi)
    movq %r14, 8(%rdi)
    movq %r13, 16(%rdi)
    movq %r12, 24(%rdi)
    movq %r11, 32(%rdi)
    movq %r10, 40(%rdi)
    movq %r9, 48(%rdi)
    movq %r8, 56(%rdi)
    movq %rdi, 64(%rdi)
    movq %rsi, 72(%rdi)
    movq %rbp, 80(%rdi)
    movq %rdx, 88(%rdi)
    movq %rcx, 96(%rdi)
    movq %rbx, 104(%rdi)
    movq %rax, 112(%rdi)
    movq %rsp, g_ctxsw_last_out_rsp(%rip)
    movq %rsp, 120(%rdi)
    leaq 1f(%rip), %rax
    movq %rax, g_ctxsw_last_out_rip(%rip)
    movq %rax, 128(%rdi)
    pushfq
    popq %rax
    movq %rax, g_ctxsw_last_out_rflags(%rip)
    movq %rax, 136(%rdi)
    movq $0x08, 144(%rdi)
    movq $0x10, 152(%rdi)
    movq %rsp, 160(%rdi)
    movq %cr3, %rax
    movq %rax, 168(%rdi)

    # An incoming context pointer (and the RIP it restores) may still be a
    # lower-half address from the boot-time physical alias. A negative value is
    # already higher-half; anything else is rebased onto
    # KERNEL_HIGHER_HALF_BASE before it is dereferenced or returned to.
    movq %rsi, %rdx
    testq %rdx, %rdx
    js 7f
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rdx
7:
    movq %rsi, g_ctxsw_last_in_ctx(%rip)
    movq 120(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rsp(%rip)
    movq 128(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rip(%rip)
    movq 136(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rflags(%rip)
    # Restore the incoming context and stage RFLAGS/RIP on the new stack so a
    # plain ret returns into the restored execution stream.
    movq 0(%rdx), %r15
    movq 8(%rdx), %r14
    movq 16(%rdx), %r13
    movq 24(%rdx), %r12
    movq 40(%rdx), %r10
    movq 48(%rdx), %r9
    movq 56(%rdx), %r8
    movq 64(%rdx), %rdi
    movq 72(%rdx), %rsi
    movq 80(%rdx), %rbp
    movq 104(%rdx), %rbx
    movq 120(%rdx), %r10
    movq 136(%rdx), %rax
    movq 128(%rdx), %rcx
    movq 144(%rdx), %r11
    testq %rdx, %rdx
    js 8f
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rdx
8:
    movq 168(%rdx), %r8
    movq %r8, g_current_pml4_phys(%rip)
    movq %r8, %cr3
    movq 0(%rdx), %r15
    movq %r10, %rsp
    testb $0x3, %r11b
    jne 2f
    testq %rcx, %rcx
    js 10f
    pushq %r15
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rcx
    popq %r15
10:
    subq $16, %rsp
    movq %rax, (%rsp)
    movq %rcx, 8(%rsp)
    movq %rdx, g_ctx_restore_ctx(%rip)
    movq %rcx, g_ctx_restore_rip(%rip)
    movq %rsp, g_ctx_restore_rsp(%rip)
    movq %rax, g_ctx_restore_rflags(%rip)
    movq 56(%rdx), %r8
    movq 40(%rdx), %r10
    movq 32(%rdx), %r11
    popfq
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq 112(%rdx), %rax
    movq 96(%rdx), %rcx
    movq 88(%rdx), %rdx
    movb $0, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    ret
2:
    subq $40, %rsp
    movq %rcx, 0(%rsp)
    movq %r11, 8(%rsp)
    movq %rax, 16(%rsp)
    movq 160(%rdx), %r11
    movq %r11, 24(%rsp)
    movq 152(%rdx), %r11
    movq %r11, 32(%rsp)
    movq %rdx, g_ctx_restore_ctx(%rip)
    movq %rcx, g_ctx_restore_rip(%rip)
    movq %rsp, g_ctx_restore_rsp(%rip)
    movq %rax, g_ctx_restore_rflags(%rip)
    fxrstor64 CTX_FP_STATE(%rdx)
    movq 56(%rdx), %r8
    movq 40(%rdx), %r10
    movq 32(%rdx), %r11
    movq 112(%rdx), %rax
    movq 96(%rdx), %rcx
    movq 88(%rdx), %rdx
    movb $0, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    iretq
# The ring-0 resume point: where a context saved by this routine comes back.
# `leaq 1f(%rip)` above stores it as out->rip, so a context that was SAVED here
# always carries it.
#
# Exported because one context is not saved here. A kernel worker is dispatched
# through process_run_worker_on_stack, which snapshots the scheduler context by
# hand -- callee-saved registers and rsp -- and cannot name this label from C.
# A CPU whose first dispatch was a worker therefore had sched_ctx.rip == 0, and
# the worker's first process_yield returned to 0 (#163).
    .globl context_switch_resume
context_switch_resume:
1:
    movb $0, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    ret

# context_switch_to(process_context_t *in)
#
# Entry: rdi = context to restore, subject to the same lower-half rebasing as
# context_switch. Runs on the caller's kernel stack, which it abandons.
# Exit: never returns to its caller. Restores rsp/CR3/GPRs from the context and
# resumes it with ret (CS.RPL 0) or iretq (CS.RPL 3, also restoring ss and the
# user rsp). The caller's stack contents are not preserved and no register is
# handed back.
# Clears cpu_local_t.in_context_switch immediately before the transfer.
context_switch_to:
    # context_switch_to is the one-way variant used when no outgoing task state
    # needs to be saved, for example when jumping from the scheduler context
    # into the very first runnable task or the preempt trampoline.
    movb $1, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    movq %rdi, %rdx
    testq %rdx, %rdx
    js 6f
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rdx
6:
    movq %rdi, g_ctxsw_last_in_ctx(%rip)
    movq 120(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rsp(%rip)
    movq 128(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rip(%rip)
    movq 136(%rdx), %rax
    movq %rax, g_ctxsw_last_in_rflags(%rip)
    movq 0(%rdx), %r15
    movq 8(%rdx), %r14
    movq 16(%rdx), %r13
    movq 24(%rdx), %r12
    movq 40(%rdx), %r10
    movq 48(%rdx), %r9
    movq 56(%rdx), %r8
    movq 64(%rdx), %rdi
    movq 72(%rdx), %rsi
    movq 80(%rdx), %rbp
    movq 104(%rdx), %rbx
    movq 120(%rdx), %r10
    movq 136(%rdx), %rax
    movq 128(%rdx), %rcx
    movq 144(%rdx), %r11
    testq %rdx, %rdx
    js 9f
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rdx
9:
    movq 168(%rdx), %r8
    movq %r8, g_current_pml4_phys(%rip)
    movq %r8, %cr3
    movq 0(%rdx), %r15
    movq %r10, %rsp
    testb $0x3, %r11b
    jne 3f
    testq %rcx, %rcx
    js 11f
    pushq %r15
    movabs $KERNEL_HIGHER_HALF_BASE, %r15
    addq %r15, %rcx
    popq %r15
11:
    subq $16, %rsp
    movq %rax, (%rsp)
    movq %rcx, 8(%rsp)
    movq %rdx, g_ctx_restore_ctx(%rip)
    movq %rcx, g_ctx_restore_rip(%rip)
    movq %rsp, g_ctx_restore_rsp(%rip)
    movq %rax, g_ctx_restore_rflags(%rip)
    movq 56(%rdx), %r8
    movq 40(%rdx), %r10
    movq 32(%rdx), %r11
    popfq
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq 112(%rdx), %rax
    movq 96(%rdx), %rcx
    movq 88(%rdx), %rdx
    movb $0, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    ret
3:
    subq $40, %rsp
    movq %rcx, 0(%rsp)
    movq %r11, 8(%rsp)
    movq %rax, 16(%rsp)
    movq 160(%rdx), %r11
    movq %r11, 24(%rsp)
    movq 152(%rdx), %r11
    movq %r11, 32(%rsp)
    movq %rdx, g_ctx_restore_ctx(%rip)
    movq %rcx, g_ctx_restore_rip(%rip)
    movq %rsp, g_ctx_restore_rsp(%rip)
    movq %rax, g_ctx_restore_rflags(%rip)
    fxrstor64 CTX_FP_STATE(%rdx)
    movq 56(%rdx), %r8
    movq 40(%rdx), %r10
    movq 32(%rdx), %r11
    movq 112(%rdx), %rax
    movq 96(%rdx), %rcx
    movq 88(%rdx), %rdx
    movb $0, %gs:CPU_LOCAL_IN_CTX_SW_OFFSET
    iretq

.global process_preempt_trampoline
# process_preempt_trampoline - resume target planted by the timer IRQ handler.
#
# Entry: reached by the iretq at the end of the IRQ 0 stub, never by a call, and
# always with CS = the kernel code selector (the stub rejects any other rewrite).
# Takes no arguments; the interrupted register state has already been restored
# by that iretq and is discarded here.
# Exit: does not return. Tail-jumps into context_switch_to with this CPU's
# scheduler context, so the next scheduling decision is made on the scheduler's
# own stack rather than on the preempted thread's.
process_preempt_trampoline:
    # Timer IRQ preemption rewrites the interrupted RIP to this symbol. Instead
    # of re-entering user code directly, control returns to the scheduler
    # context, which can then pick the next runnable process normally.
    call cpu_local_sched_ctx
    movq %rax, %rdi
    jmp context_switch_to

.global arch_call_on_stack
# arch_call_on_stack(stack_top, fn, a0, a1, a2) - see include/arch/arch_context.h.
#
# Entry: rdi = stack_top (16-byte aligned), rsi = fn, rdx/rcx/r8 = a0/a1/a2.
# Calls fn(a0, a1, a2) with rsp = stack_top, then returns fn's rax on the
# caller's stack. An ordinary SysV call on both sides, so every caller-saved
# register (GPRs and vector registers alike) is clobbered exactly as the ABI
# says and no inline-asm clobber list has to enumerate them. rbp anchors the
# caller's stack across the call and keeps the frame-pointer chain intact for
# panic backtraces; it is callee-saved, so fn preserves it.
arch_call_on_stack:
    pushq %rbp
    movq %rsp, %rbp
    movq %rdi, %rsp
    movq %rsi, %rax
    movq %rdx, %rdi
    movq %rcx, %rsi
    movq %r8, %rdx
    call *%rax
    movq %rbp, %rsp
    popq %rbp
    ret
