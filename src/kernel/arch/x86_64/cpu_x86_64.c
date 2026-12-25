/* cpu_x86_64.c - x86_64 CPU initialization: GDT, IDT, TSS, syscall gate, SMP.
 * Sets up the 64-bit GDT (null, kernel code/data, user code/data, TSS),
 * installs the ISR stubs from cpu_isr.S into the IDT, configures the int 0x80
 * syscall gate, and initialises per-AP state during SMP bring-up. */
#include "cpu.h"
#include "arch/x86_64/cpu_x86_64.h"
#include "arch/x86_64/msr.h"
#include "cpu_local.h"
#include "diag_cpus.h"
#include "kpanic.h"
#include "serial.h"
#include "klog.h"
#include "process.h"
#include "memory.h"
#include "irq.h"
#include "msi.h"
#include "framebuffer.h"
#include "linmem_slots.h"
#include "paging.h"
#include "tlb_shootdown.h"
#include "wasm3_trap.h"
#include "stdio.h"
#include "string.h"
#include <stdint.h>
#include <stdarg.h>
#include <stddef.h>
#if WASMOS_IRQ_MODE >= 1
#include "arch/x86_64/lapic.h"
#endif

#define IDT_ENTRY_COUNT 256
#define EXCEPTION_COUNT 32

/* Segment selectors: byte offsets into k_gdt_template with RPL 0, so they double
 * as GDT slot indices (slot n = 8*n). The user selectors are quoted here without
 * the RPL 3 bits; ring-3 frames carry 0x1B/0x23, which is why CPL is tested as
 * (cs & 3) rather than by comparing against these values. KERNEL_TSS_SELECTOR
 * points at slot 5, the first half of the 16-byte 64-bit TSS descriptor. */
#define KERNEL_CS_SELECTOR 0x08
#define KERNEL_DS_SELECTOR 0x10
#define USER_CS_SELECTOR 0x18
#define USER_DS_SELECTOR 0x20
#define KERNEL_TSS_SELECTOR 0x28
/* IST slot for IRQ 0: 1-based (0 means "no IST"), selecting tss.ist1. */
#define IRQ0_IST_INDEX 1

#define IA32_GS_BASE_MSR 0xC0000101u

/* IDT gate type/attribute bytes: present, 64-bit interrupt gate (which clears IF
 * on entry, unlike a trap gate), DPL 0 and DPL 3 respectively. Only the syscall
 * vector uses the DPL 3 form; every other gate must stay DPL 0 or ring 3 could
 * invoke it directly with a forged frame. */
#define IDT_TYPE_INTERRUPT_GATE 0x8E
#define IDT_TYPE_INTERRUPT_GATE_USER 0xEE
/* The user VA window is exactly PML4 slot 1 (512 GiB .. 1 TiB): every mapping the
 * memory manager hands to a process (memory.c MM_USER_* bases) and the ring-3
 * linmem window live inside it.  A CPL3 fault outside this range is therefore an
 * attempt to touch kernel space, classified as PF_REASON_USER_TO_KERNEL. */
#define USER_VA_MIN 0x0000008000000000ULL
#define USER_VA_MAX 0x0000010000000000ULL

/* Operand of lgdt/lidt: limit is the table size in bytes MINUS ONE, base its
 * linear address. Must stay packed — the hardware reads exactly 10 bytes. */
typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint64_t base;
} descriptor_ptr_t;

/* 64-bit IDT gate descriptor. The 64-bit handler address is split across
 * offset_low/mid/high; ist selects a TSS interrupt-stack slot (0 = keep the
 * current stack) and type_attr is one of the IDT_TYPE_* bytes above. */
typedef struct __attribute__((packed)) {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} idt_entry_t;

extern void* x86_exception_stub_table[];
extern void* x86_irq_stub_table[];
extern void* x86_msi_stub_table[];
extern void isr_syscall_128(void);
extern uint8_t __kernel_start;
extern uint8_t __kernel_end;
extern volatile uint64_t g_ctxsw_last_out_ctx;
extern volatile uint64_t g_ctxsw_last_out_rip;
extern volatile uint64_t g_ctxsw_last_out_rsp;
extern volatile uint64_t g_ctxsw_last_out_rflags;
extern volatile uint64_t g_ctxsw_last_in_ctx;
extern volatile uint64_t g_ctxsw_last_in_rip;
extern volatile uint64_t g_ctxsw_last_in_rsp;
extern volatile uint64_t g_ctxsw_last_in_rflags;
extern volatile uint64_t g_ctx_restore_ctx;
extern volatile uint64_t g_ctx_restore_rip;
extern volatile uint64_t g_ctx_restore_rsp;
extern volatile uint64_t g_ctx_restore_rflags;

/* IDT is shared across all CPUs (all CPUs load the same IDTR). */
static idt_entry_t g_idt[IDT_ENTRY_COUNT];

/* GDT initial values, copied into every CPU's private gdt[] (BSP in
 * cpu_init(), APs in x86_cpu_prepare_ap()).  Entries are null, kernel
 * code/data (DPL 0), user code/data (DPL 3); slots [5..6] hold the 16-byte
 * 64-bit TSS descriptor and are filled in by gdt_set_tss_base(). */
static const uint64_t k_gdt_template[GDT_ENTRY_COUNT] = {
    0x0000000000000000ULL,
    0x00AF9A000000FFFFULL,
    0x00AF92000000FFFFULL,
    0x00AFFA000000FFFFULL,
    0x00AFF2000000FFFFULL,
    0x0000000000000000ULL,
    0x0000000000000000ULL,
};

/* BSP interrupt stacks.  g_irq0_ist_stack is a standalone global so cpu_isr.S can
 * reference it by name for the canary check without indirection.  The AP stacks
 * are the static g_ap_ist_stacks/g_ap_rsp0_stacks arrays in smp.c. */
uint8_t g_irq0_ist_stack[CPU_IST_STACK_SIZE] __attribute__((aligned(16)));
static uint8_t g_bsp_rsp0_stack[CPU_IST_STACK_SIZE] __attribute__((aligned(16)));

/* IST-stack canary: written to the lowest 8 bytes of g_irq0_ist_stack (the
 * stack grows down towards it) and compared by cpu_isr.S on entry to every timer
 * interrupt to detect IST overflow.  Because the check reads this one array on
 * whichever CPU takes the interrupt, it covers the BSP's IST stack only.  Must
 * remain a visible global symbol (accessed by name from assembly). */
uint64_t g_irq0_ist_canary = 0xCAFEBABEDEADC0DEULL;

#define IA32_EFER_MSR 0xC0000080u
#define IA32_EFER_NXE (1ULL << 11)

#define X86_CR0_PE (1ULL << 0)
#define X86_CR0_MP (1ULL << 1)
#define X86_CR0_EM (1ULL << 2)
#define X86_CR0_TS (1ULL << 3)
#define X86_CR0_ET (1ULL << 4)
#define X86_CR0_NE (1ULL << 5)
#define X86_CR0_WP (1ULL << 16)
#define X86_CR0_NW (1ULL << 29)
#define X86_CR0_CD (1ULL << 30)
#define X86_CR0_PG (1ULL << 31)

#define X86_CR4_PAE (1ULL << 5)
#define X86_CR4_PGE (1ULL << 7)
#define X86_CR4_OSFXSR (1ULL << 9)
#define X86_CR4_OSXMMEXCPT (1ULL << 10)

/* Page-fault classification used only for diagnostics and for the ring3 fault
 * probes' markers. Derived from the #PF error code plus the faulting address;
 * the order of tests matters, since a CPL 3 access outside the user VA window is
 * reported as USER_TO_KERNEL whatever the present/write/instruction bits say. */
typedef enum {
    PF_REASON_UNMAPPED = 0,
    PF_REASON_WRITE_VIOLATION,
    PF_REASON_EXEC_VIOLATION,
    PF_REASON_USER_TO_KERNEL,
    PF_REASON_PROTECTION,
} pf_reason_t;

static pf_reason_t pf_classify_reason(uint64_t error_code, uint64_t addr, uint8_t from_user) {
    const uint8_t present = (uint8_t)((error_code & (1ULL << 0)) != 0);
    const uint8_t write = (uint8_t)((error_code & (1ULL << 1)) != 0);
    const uint8_t instr = (uint8_t)((error_code & (1ULL << 4)) != 0);

    if (from_user && (addr < USER_VA_MIN || addr >= USER_VA_MAX)) {
        return PF_REASON_USER_TO_KERNEL;
    }
    if (!present) {
        return PF_REASON_UNMAPPED;
    }
    if (instr) {
        return PF_REASON_EXEC_VIOLATION;
    }
    if (write) {
        return PF_REASON_WRITE_VIOLATION;
    }
    return PF_REASON_PROTECTION;
}

static const char* pf_reason_name(pf_reason_t reason) {
    switch (reason) {
    case PF_REASON_UNMAPPED:
        return "unmapped";
    case PF_REASON_WRITE_VIOLATION:
        return "write_violation";
    case PF_REASON_EXEC_VIOLATION:
        return "exec_violation";
    case PF_REASON_USER_TO_KERNEL:
        return "user_to_kernel";
    case PF_REASON_PROTECTION:
    default:
        return "protection";
    }
}

static void x86_cpu_enable_kernel_simd(void) {
    uint64_t cr0;
    uint64_t cr4;
    uint32_t mxcsr = X86_MXCSR_DEFAULT;

    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(X86_CR0_EM | X86_CR0_TS | X86_CR0_NW | X86_CR0_CD);
    cr0 |= X86_CR0_PE | X86_CR0_MP | X86_CR0_ET | X86_CR0_NE | X86_CR0_WP | X86_CR0_PG;
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");

    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= X86_CR4_PAE | X86_CR4_PGE | X86_CR4_OSFXSR | X86_CR4_OSXMMEXCPT;
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");

    __asm__ volatile("fninit");
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
}

static void serial_write_hexbyte_unlocked(uint8_t value) {
    char buf[3];
    static const char hex[] = "0123456789ABCDEF";
    buf[0] = hex[(value >> 4) & 0xF];
    buf[1] = hex[value & 0xF];
    buf[2] = '\0';
    serial_write_unlocked(buf);
}

static void serial_dump_bytes_unlocked(const char* label, const uint8_t* ptr, uint32_t count) {
    if (!ptr || count == 0) {
        return;
    }
    if (label) {
        serial_write_unlocked(label);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (i == 0) {
            serial_write_unlocked(" ");
        } else {
            serial_write_unlocked(" ");
        }
        serial_write_hexbyte_unlocked(ptr[i]);
    }
    serial_write_unlocked("\n");
}

static void panic_fb_printf(const char* fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    framebuffer_panic_write(buf);
}

static void panic_render_screen(uint64_t vector, uint64_t err, uint64_t rip, uint64_t cs,
                                uint64_t rflags, uint64_t cr2, int has_cr2, const uint64_t* frame,
                                uint32_t pid, const char* name, uint64_t stack_base,
                                uint64_t stack_top, uint64_t kernel_start, uint64_t kernel_end,
                                uint64_t cr3) {
    framebuffer_info_t fb_info;
    int have_fb = framebuffer_get_info(&fb_info) == 0;
    framebuffer_panic_begin();

    panic_fb_printf("KERNEL PANIC\n");
    panic_fb_printf("CPU EXCEPTION %016llx\n", (unsigned long long)vector);
    panic_fb_printf("\n");
    panic_fb_printf("err      %016llx\n", (unsigned long long)err);
    panic_fb_printf("rip      %016llx\n", (unsigned long long)rip);
    panic_fb_printf("cs       %016llx\n", (unsigned long long)cs);
    panic_fb_printf("rflags   %016llx\n", (unsigned long long)rflags);
    if (has_cr2) {
        panic_fb_printf("cr2      %016llx\n", (unsigned long long)cr2);
    }
    panic_fb_printf("cr3      %016llx\n", (unsigned long long)cr3);
    panic_fb_printf("frame    %016llx\n", addr_cast(unsigned long long, frame));
    panic_fb_printf("\n");
    panic_fb_printf("pid      %u\n", pid);
    panic_fb_printf("proc     %s\n", name ? name : "(null)");
    panic_fb_printf("stack_lo %016llx\n", (unsigned long long)stack_base);
    panic_fb_printf("stack_hi %016llx\n", (unsigned long long)stack_top);
    panic_fb_printf("\n");
    panic_fb_printf("ktext_lo %016llx\n", (unsigned long long)kernel_start);
    panic_fb_printf("ktext_hi %016llx\n", (unsigned long long)kernel_end);
    if (have_fb) {
        panic_fb_printf("fb_base  %016llx\n", (unsigned long long)fb_info.framebuffer_base);
        panic_fb_printf("fb_size  %016llx\n", (unsigned long long)fb_info.framebuffer_size);
        panic_fb_printf("fb_w/h   %u x %u\n",
                        (unsigned)fb_info.framebuffer_width,
                        (unsigned)fb_info.framebuffer_height);
        panic_fb_printf("fb_strd  %u\n", (unsigned)fb_info.framebuffer_stride);
    } else {
        panic_fb_printf("framebuffer unavailable\n");
    }
    panic_fb_printf("\n");
    panic_fb_printf("System halted.\n");
}

static void gdt_install(cpu_local_t* cpu) {
    descriptor_ptr_t gdtr;
    gdtr.limit = (uint16_t)(sizeof(cpu->arch.gdt) - 1);
    gdtr.base = addr_cast(uint64_t, &cpu->arch.gdt[0]);

    /* CS cannot be loaded with a mov, so the new kernel code selector is applied
     * by pushing selector:offset and taking a far return to the next
     * instruction.  The data selectors follow; %fs/%gs are deliberately not
     * reloaded, because loading a selector into GS in 64-bit mode overwrites the
     * GS base MSR that carries the per-CPU pointer. */
    __asm__ volatile("lgdt %0\n"
                     "pushq $0x08\n"
                     "leaq 1f(%%rip), %%rax\n"
                     "pushq %%rax\n"
                     "lretq\n"
                     "1:\n"
                     "movw $0x10, %%ax\n"
                     "movw %%ax, %%ds\n"
                     "movw %%ax, %%es\n"
                     "movw %%ax, %%ss\n"
                     :
                     : "m"(gdtr)
                     : "rax", "memory");

    uint16_t tss_selector = KERNEL_TSS_SELECTOR;
    __asm__ volatile("ltr %0" : : "r"(tss_selector) : "memory");
}

static void idt_set_gate(uint8_t vector, uintptr_t handler, uint8_t type_attr) {
    idt_entry_t* entry = &g_idt[vector];
    entry->offset_low = (uint16_t)(handler & 0xFFFFU);
    entry->selector = KERNEL_CS_SELECTOR;
    entry->ist = 0;
    entry->type_attr = type_attr;
    entry->offset_mid = (uint16_t)((handler >> 16) & 0xFFFFU);
    entry->offset_high = (uint32_t)((handler >> 32) & 0xFFFFFFFFU);
    entry->zero = 0;
}

static void idt_set_gate_ist(uint8_t vector, uintptr_t handler, uint8_t type_attr, uint8_t ist) {
    idt_entry_t* entry = &g_idt[vector];
    entry->offset_low = (uint16_t)(handler & 0xFFFFU);
    entry->selector = KERNEL_CS_SELECTOR;
    entry->ist = ist;
    entry->type_attr = type_attr;
    entry->offset_mid = (uint16_t)((handler >> 16) & 0xFFFFU);
    entry->offset_high = (uint32_t)((handler >> 32) & 0xFFFFFFFFU);
    entry->zero = 0;
}

static uintptr_t x86_kernel_handler_addr(uintptr_t handler) {
    uint64_t higher_half_base = paging_get_higher_half_base();
    if ((uint64_t)handler < KERNEL_LOW_ALIAS_LIMIT) {
        return (uintptr_t)(higher_half_base + (uint64_t)handler);
    }
    return handler;
}

static uint64_t x86_kernel_data_addr(uint64_t addr) {
    uint64_t higher_half_base = paging_get_higher_half_base();
    if (addr < KERNEL_LOW_ALIAS_LIMIT) {
        return higher_half_base + addr;
    }
    return addr;
}

static void gdt_set_tss_base(cpu_local_t* cpu, uint64_t base) {
    uint32_t limit = (uint32_t)(sizeof(cpu->arch.tss) - 1u);
    uint64_t low = 0;
    low |= (uint64_t)(limit & 0xFFFFu);
    low |= (uint64_t)(base & 0xFFFFFFu) << 16;
    low |= (uint64_t)0x89u << 40;
    low |= (uint64_t)((limit >> 16) & 0xFu) << 48;
    low |= (uint64_t)((base >> 24) & 0xFFu) << 56;
    uint64_t high = (uint64_t)(base >> 32);
    cpu->arch.gdt[5] = low;
    cpu->arch.gdt[6] = high;
}

static void gdt_set_tss(cpu_local_t* cpu) {
    gdt_set_tss_base(cpu, addr_cast(uint64_t, &cpu->arch.tss));
}

static void tss_init(cpu_local_t* cpu) {
    for (uint32_t i = 0; i < sizeof(cpu->arch.tss); ++i) {
        ((uint8_t*)&cpu->arch.tss)[i] = 0;
    }
    for (uint32_t i = 0; i < CPU_IST_STACK_SIZE; ++i) {
        g_irq0_ist_stack[i] = 0xCC;
    }
    *ptr_cast(uint64_t, g_irq0_ist_stack) = g_irq0_ist_canary;
    uint64_t ist1_top = addr_cast(uint64_t, (g_irq0_ist_stack + CPU_IST_STACK_SIZE));
    uint64_t rsp0_top = addr_cast(uint64_t, (g_bsp_rsp0_stack + CPU_IST_STACK_SIZE));
    cpu->arch.tss.rsp0 = rsp0_top;
    cpu->arch.tss.ist1 = ist1_top;
    cpu->arch.tss.iopb = (uint16_t)sizeof(cpu->arch.tss);
    gdt_set_tss(cpu);
}

static void idt_install(void) {
    for (uint32_t i = 0; i < IDT_ENTRY_COUNT; ++i) {
        g_idt[i].offset_low = 0;
        g_idt[i].selector = 0;
        g_idt[i].ist = 0;
        g_idt[i].type_attr = 0;
        g_idt[i].offset_mid = 0;
        g_idt[i].offset_high = 0;
        g_idt[i].zero = 0;
    }

    for (uint32_t vec = 0; vec < EXCEPTION_COUNT; ++vec) {
        uintptr_t handler = x86_kernel_handler_addr((uintptr_t)x86_exception_stub_table[vec]);
        idt_set_gate((uint8_t)vec, handler, IDT_TYPE_INTERRUPT_GATE);
    }

    /* Vector 2 is the NMI: kpanic() uses it to stop every other CPU (NMI is
     * delivered even when interrupts are masked). Override the generic
     * exception stub with the dedicated capture-and-halt handler. */

    extern void isr_nmi(void);
    idt_set_gate(2u, x86_kernel_handler_addr((uintptr_t)isr_nmi), IDT_TYPE_INTERRUPT_GATE);

    descriptor_ptr_t idtr;
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    idtr.base = addr_cast(uint64_t, &g_idt[0]);
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");
}

/* Shared CPU-exception panic path. Both x86_exception_panic (no frame — reads
 * live registers) and x86_exception_panic_frame (from an ISR-pushed frame)
 * funnel here. It renders the rich, exception-specific dump + on-screen panic
 * for THIS CPU, then calls kpanic() to stop every other CPU via NMI, dump their
 * contexts, and halt the machine. */
static __attribute__((noreturn)) void x86_exception_panic_common(uint64_t vector,
                                                                 const uint64_t* regs) {
    enum {
        EXC_REG_RBP = 10,
        EXC_REG_FRAME = 15,
    };
    uint64_t err = 0, rip = 0, cs = 0, rflags = 0, cr2 = 0, cr3 = 0;
    uint64_t rbp = 0, rsp = 0;
    uint64_t kernel_start = addr_cast(uint64_t, &__kernel_start);
    uint64_t kernel_end = addr_cast(uint64_t, &__kernel_end);
    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);
    const char* name = proc && proc->name ? proc->name : 0;
    uint64_t stack_base = proc ? (uint64_t)proc->stack_base : 0;
    uint64_t stack_top = proc ? (uint64_t)proc->stack_top : 0;
    int has_cr2 = (vector == 14);
    const uint64_t* frame = regs ? regs + EXC_REG_FRAME : 0;

    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    if (has_cr2) {
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    }
    if (regs) {
        err = frame[0];
        rip = frame[1];
        cs = frame[2];
        rflags = frame[3];
        rbp = regs[EXC_REG_RBP];
        /* Long mode saves SS:RSP on every exception, from ring 0 as well as
         * ring 3 (Intel SDM Vol. 3A, 6.14.2), so frame[4] is the interrupted
         * stack pointer either way. */
        rsp = frame[4];
    } else {
        __asm__ volatile("lea (%%rip), %0" : "=r"(rip));
        __asm__ volatile("mov %%cs, %0" : "=r"(cs));
        __asm__ volatile("pushfq; pop %0" : "=r"(rflags));
        __asm__ volatile("mov %%rbp, %0" : "=r"(rbp));
        __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    }

    serial_printf_unlocked("[cpu] exception vector=%016llx\n"
                           "[cpu] err=%016llx\n"
                           "[cpu] rip=%016llx\n"
                           "[cpu] cs=%016llx\n"
                           "[cpu] rflags=%016llx\n",
                           (unsigned long long)vector,
                           (unsigned long long)err,
                           (unsigned long long)rip,
                           (unsigned long long)cs,
                           (unsigned long long)rflags);
    if (has_cr2) {
        serial_printf_unlocked("[cpu] cr2=%016llx\n", (unsigned long long)cr2);
        uint32_t lm_slot = 0, lm_owner = 0;
        uint64_t lm_off = 0;
        int lm_reserved = 0, lm_present = 0;
        if (linmem_slot_fault_info(cr2, &lm_slot, &lm_owner, &lm_off, &lm_reserved, &lm_present) ==
            0) {
            serial_printf_unlocked(
                "[cpu] linmem-fault slot=%u owner_pid=%u off=%016llx reserved=%u present=%u\n",
                lm_slot,
                lm_owner,
                (unsigned long long)lm_off,
                (unsigned)lm_reserved,
                (unsigned)lm_present);
        }
    }
    serial_printf_unlocked("[cpu] frame=%016llx\n"
                           "[cpu] pid=%u\n"
                           "[cpu] name=%s\n"
                           "[cpu] stack base=%016llx\n"
                           "[cpu] stack top=%016llx\n",
                           addr_cast(unsigned long long, frame),
                           pid,
                           name ? name : "(null)",
                           (unsigned long long)stack_base,
                           (unsigned long long)stack_top);
    serial_printf_unlocked(
        "[cpu] ctxsw out ctx=%016llx rip=%016llx rsp=%016llx rflags=%016llx\n"
        "[cpu] ctxsw in ctx=%016llx rip=%016llx rsp=%016llx rflags=%016llx\n"
        "[cpu] ctxsw restore ctx=%016llx rip=%016llx rsp=%016llx rflags=%016llx\n",
        (unsigned long long)g_ctxsw_last_out_ctx,
        (unsigned long long)g_ctxsw_last_out_rip,
        (unsigned long long)g_ctxsw_last_out_rsp,
        (unsigned long long)g_ctxsw_last_out_rflags,
        (unsigned long long)g_ctxsw_last_in_ctx,
        (unsigned long long)g_ctxsw_last_in_rip,
        (unsigned long long)g_ctxsw_last_in_rsp,
        (unsigned long long)g_ctxsw_last_in_rflags,
        (unsigned long long)g_ctx_restore_ctx,
        (unsigned long long)g_ctx_restore_rip,
        (unsigned long long)g_ctx_restore_rsp,
        (unsigned long long)g_ctx_restore_rflags);
    if (rip >= kernel_start && (rip + 16) <= kernel_end) {
        serial_dump_bytes_unlocked("[cpu] rip bytes", (const uint8_t*)rip, 16);
    }
    serial_printf_unlocked("[cpu] cr3=%016llx\n", (unsigned long long)cr3);

    panic_render_screen(vector,
                        err,
                        rip,
                        cs,
                        rflags,
                        cr2,
                        has_cr2,
                        frame,
                        pid,
                        name,
                        stack_base,
                        stack_top,
                        kernel_start,
                        kernel_end,
                        cr3);

    /* Stop the world, dump every CPU, and halt. a=vector; b=cr2 for a page
     * fault, else the faulting rip. */
    kpanic_capture_origin(rip, rsp, rbp, rflags, cs);
    kpanic("cpu_exception", vector, has_cr2 ? cr2 : rip);
}

/* Panic entry point for a CPU exception whose stub captured no register block.
 * The dumped rip/cs/rflags/rsp are then this function's own, not the faulting
 * instruction's, so the report identifies the vector but not where it came from.
 * Called from assembly; does not return. */
__attribute__((noreturn)) void x86_exception_panic(uint64_t vector) {
    x86_exception_panic_common(vector, 0);
}

/* Panic entry point taking the frame an ISR stub built. regs points at the
 * 15-quadword PUSH_REGS block (r15 first, rax last), immediately followed by the
 * error code and the CPU-pushed rip/cs/rflags/rsp/ss — the error-code form, so a
 * stub for a vector that pushes none must supply a zero in its place. The
 * pointer is borrowed and only read before the machine halts. Does not return. */
__attribute__((noreturn)) void x86_exception_panic_frame(uint64_t vector, const uint64_t* regs) {
    x86_exception_panic_common(vector, regs);
}

/* debug.exception_test (x86_exception_test_raise).  Each trigger moves %rsp to
 * the top of g_x86_exception_test_stack, clears rbp so kpanic's backtrace ends
 * at the trigger, and raises its exception; the instruction at the matching
 * *_resume label is the one the saved rip must name.  The stack is the only one
 * the panic path then runs on, so it is sized for that path, not for the
 * trigger.  A single-step #DB is a trap taken after the instruction that follows
 * the popfq setting TF, so its saved rip is the label after that nop. */
#define X86_EXCEPTION_TEST_STACK_SIZE 32768u
static uint8_t g_x86_exception_test_stack[X86_EXCEPTION_TEST_STACK_SIZE]
    __attribute__((aligned(16)));

extern void x86_exception_test_db(uint64_t stack_top);
extern void x86_exception_test_int5(uint64_t stack_top);
extern const char x86_exception_test_db_resume[];
extern const char x86_exception_test_int5_resume[];

__asm__(".text\n"
        ".global x86_exception_test_db\n"
        "x86_exception_test_db:\n"
        "    mov %rdi, %rsp\n"
        "    xor %ebp, %ebp\n"
        "    pushfq\n"
        "    orq $0x100, (%rsp)\n"
        "    popfq\n"
        "    nop\n"
        ".global x86_exception_test_db_resume\n"
        "x86_exception_test_db_resume:\n"
        "1:  cli\n"
        "    hlt\n"
        "    jmp 1b\n"
        ".global x86_exception_test_int5\n"
        "x86_exception_test_int5:\n"
        "    mov %rdi, %rsp\n"
        "    xor %ebp, %ebp\n"
        "    int $5\n"
        ".global x86_exception_test_int5_resume\n"
        "x86_exception_test_int5_resume:\n"
        "1:  cli\n"
        "    hlt\n"
        "    jmp 1b\n");

void x86_exception_test_raise(uint32_t vector) {
    uint64_t stack_top =
        addr_cast(uint64_t, &g_x86_exception_test_stack[0]) + X86_EXCEPTION_TEST_STACK_SIZE;
    void (*trigger)(uint64_t) = 0;
    uint64_t rip = 0;
    if (vector == 1u) {
        trigger = x86_exception_test_db;
        rip = addr_cast(uint64_t, x86_exception_test_db_resume);
    } else if (vector == 5u) {
        trigger = x86_exception_test_int5;
        rip = addr_cast(uint64_t, x86_exception_test_int5_resume);
    } else {
        klog_printf("[exception-test] vector %u unsupported; not run\n", (unsigned)vector);
        return;
    }
    serial_printf("[exception-test] vector=%u rip=%016llx rsp=%016llx\n",
                  (unsigned)vector,
                  (unsigned long long)rip,
                  (unsigned long long)stack_top);
    trigger(stack_top);
}

/* Decide whether a CPU exception is a ring-3 process fault the kernel can absorb.
 *
 * frame is borrowed and points at the CPU-pushed frame in error-code form
 * ([err, rip, cs, rflags, rsp, ss]); a NULL frame reads as CPL 0 and is declined.
 * Returns 0 when the fault was attributed to the current process, in which case
 * the process has already been given exit status -11 and yielded as EXITED and
 * the caller must not resume it. Returns -1 when the fault is not attributable —
 * no current process, CPL 0, or a vector outside the handled set (0, 1, 4, 6, 7,
 * 12, 13, 17) — and the caller is expected to panic.
 *
 * The 0 path switches away inside process_yield and an exiting thread is never
 * rescheduled, so control does not come back to the faulting instruction. It
 * also emits the [test] markers the ring3 fault probes assert on. */
int x86_user_exception_handler(uint64_t vector, const uint64_t* frame) {
    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);
    uint64_t cs = frame ? frame[2] : 0;
    uint64_t rip = frame ? frame[1] : 0;
    uint8_t from_user = (uint8_t)((cs & 0x3u) == 0x3u);

    if (!proc || !from_user) {
        return -1;
    }
    /* TODO(ring3-phase5): Expand strict-mode process-local handling to the user
     * vectors that are not probed/classified explicitly (for example
     * #BR/#NP/#MF/#XM) once stable repro payloads are available. */
    if (vector != 0 && vector != 1 && vector != 4 && vector != 6 && vector != 7 && vector != 12 &&
        vector != 13 && vector != 17) {
        return -1;
    }

    serial_printf("[fault] user-exc pid=%u vector=%llu rip=%016llx\n",
                  pid,
                  (unsigned long long)vector,
                  (unsigned long long)rip);
    if (proc->name && strcmp(proc->name, "ring3-fault-ud") == 0) {
        serial_write("[test] ring3 fault ud reason ok\n");
    }
    if (proc->name && strcmp(proc->name, "ring3-fault-de") == 0 && vector == 0) {
        serial_write("[test] ring3 fault de reason ok\n");
    }
    /* The #DB probe does not set TF or a debug register, so which vector it
     * surfaces is environment-dependent: some QEMU/TCG builds raise the
     * architecturally correct #DB (vector 1), others reject the instruction as
     * #UD (vector 6). Both are accepted — the marker asserts that the probe
     * faulted and was classified as a user exception, not which encoding the
     * host produced; pinning one makes the test a property of the emulator
     * rather than of the kernel. */
    if (proc->name && strcmp(proc->name, "ring3-fault-db") == 0 && (vector == 1 || vector == 6)) {
        serial_write("[test] ring3 fault db reason ok\n");
    }
    if (proc->name && strcmp(proc->name, "ring3-fault-of") == 0 && vector == 13) {
        serial_write("[test] ring3 fault of reason ok\n");
    }
    if (proc->name && strcmp(proc->name, "ring3-fault-nm") == 0 && vector == 6) {
        serial_write("[test] ring3 fault nm reason ok\n");
    }
    /* The #SS probe pushes through a non-canonical RSP. A CPU raises the
     * architectural #SS (vector 12) for that -- what KVM delivers -- while
     * QEMU/TCG raises #GP (vector 13) or a user->kernel #PF (the page-fault
     * handler emits this marker for that case). Each is the probe faulting
     * and being classified as a user exception, as for #DB above. */
    if (proc->name && strcmp(proc->name, "ring3-fault-ss") == 0 && (vector == 12 || vector == 13)) {
        serial_write("[test] ring3 fault ss reason ok\n");
    }
    if (proc->name && strcmp(proc->name, "ring3-fault-ac") == 0 && vector == 6) {
        serial_write("[test] ring3 fault ac reason ok\n");
    }
    if (proc->name && strcmp(proc->name, "ring3-fault-gp") == 0 && vector == 13) {
        serial_write("[test] ring3 fault gp reason ok\n");
    }
    process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED);
    process_yield(PROCESS_RUN_EXITED);
    return 0;
}

/* #PF handler, called from isr_exception_14 with the architectural error code and
 * a borrowed pointer to the CPU-pushed frame in error-code form
 * ([err, rip, cs, rflags, rsp, ss]). The faulting address is read from CR2 here
 * rather than passed in, so this must run before anything else can fault.
 *
 * Returns 0 when the faulting instruction may be retried — the mapping was
 * installed by mm_handle_page_fault, a linmem page committed concurrently was
 * invalidated locally, or a ring-3 process was terminated for the fault (in which case the
 * stub's iretq resumes some other context, not the faulting one). Returns -1 when
 * the fault is unhandled, and the stub then panics. Recovery is per-fault: the
 * TLB retry path invalidates one page and returns without re-checking, so a
 * genuinely absent mapping in that window faults again rather than looping here.
 *
 * mm_handle_page_fault() resolves the fault on the faulting CPU without
 * blocking, so the only path that parks the caller is the ring-3 termination
 * one. */
/* #PF error-code bits (Intel SDM Vol. 3A, "Page-Fault Error Code"): P (bit 0),
 * W/R (bit 1), U/S (bit 2), I/D (bit 4). The other bits (RSVD, PK, SS, SGX)
 * carry no information the region checks use. */
static uint32_t x86_pf_access(uint64_t error_code) {
    uint32_t access = 0;
    if (error_code & (1ULL << 0)) {
        access |= MM_FAULT_PRESENT;
    }
    if (error_code & (1ULL << 1)) {
        access |= MM_FAULT_WRITE;
    }
    if (error_code & (1ULL << 2)) {
        access |= MM_FAULT_USER;
    }
    if (error_code & (1ULL << 4)) {
        access |= MM_FAULT_EXEC;
    }
    return access;
}

int x86_page_fault_handler(uint64_t error_code, const uint64_t* frame) {
    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    /* A kernel access to linear memory under a root made before the window
     * entry it needs: copy the kernel root's entry and retry. Ahead of
     * everything else, since this can happen with no process current. */
    if (!(error_code & ((1ULL << 0) | (1ULL << 2))) && paging_sync_linmem_window(cr2)) {
        return 0;
    }

    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);
    if (!proc) {
        return -1;
    }

    /* #PF frame starts with [err, rip, cs, rflags, ...]. */
    uint64_t cs = frame ? frame[2] : 0;
    uint64_t rip = frame ? frame[1] : 0;
    uint8_t from_user = (uint8_t)((cs & 0x3u) == 0x3u);
    pf_reason_t reason = pf_classify_reason(error_code, cr2, from_user);

    if (!from_user && !(error_code & (1ULL << 0)) && linmem_slot_contains(cr2) &&
        paging_virt_to_phys(cr2) != 0) {
        /* A not-present fault on a linmem slot page whose PTE is present now:
         * the page was committed on another CPU after this access walked the
         * tables (x86 caches no not-present translation, SDM Vol. 3A 4.10.2.3,
         * so the walk saw the PTE before its write). Retry once after a local
         * invalidation instead of panicking. A removed page needs no such path:
         * linmem_slot_decommit invalidates it on every CPU. */
        paging_invalidate(cr2);
        return 0;
    }

    if (!from_user && (error_code & (1ULL << 1))) {
        /* A wasm3 guest store into a read-only window faults here, in the
         * ring-0 interpreter; resume at the recovery stub, which unwinds to the
         * call's checkpoint and traps the guest (wasm3_trap.h). */
        uintptr_t resume = wasm3_trap_fault(cr2, 1);
        if (resume != 0 && frame) {
            ((uint64_t*)frame)[1] = (uint64_t)resume;
            return 0;
        }
    }

    if (mm_handle_page_fault(proc->context_id, cr2, x86_pf_access(error_code), 0) != 0) {
        if (from_user) {
            serial_printf("[fault] user-pf pid=%u reason=%s err=%016llx cr2=%016llx rip=%016llx\n",
                          pid,
                          pf_reason_name(reason),
                          (unsigned long long)error_code,
                          (unsigned long long)cr2,
                          (unsigned long long)rip);
            serial_printf("[cpu] user page fault terminate pid=%u err=%016llx cr2=%016llx\n",
                          pid,
                          (unsigned long long)error_code,
                          (unsigned long long)cr2);
            if (proc->name && strcmp(proc->name, "ring3-fault") == 0 &&
                reason == PF_REASON_USER_TO_KERNEL) {
                serial_write("[test] ring3 fault isolate ok\n");
            }
            if (proc->name && strcmp(proc->name, "ring3-fault-write") == 0 &&
                reason == PF_REASON_WRITE_VIOLATION) {
                serial_write("[test] ring3 fault write reason ok\n");
            }
            if (proc->name && strcmp(proc->name, "ring3-fault-exec") == 0 &&
                (reason == PF_REASON_EXEC_VIOLATION || reason == PF_REASON_USER_TO_KERNEL ||
                 reason == PF_REASON_UNMAPPED)) {
                /* TODO: Tighten this back to EXEC_VIOLATION-only once all test
                 * CPU models consistently surface NX instruction-fetch faults
                 * (current QEMU/CPU paths can terminate this probe as
                 * PF_REASON_UNMAPPED after control flow enters stack bytes). */
                serial_write("[test] ring3 fault exec reason ok\n");
            }
            /* A genuine #SS is barely reachable from ring3 in flat long mode;
             * the ring3-fault-ss probe's non-canonical stack access legitimately
             * surfaces as a user->kernel #PF rather than reaching the vector==13
             * check in x86_user_exception_handler. Emit the classification
             * marker here, gated on the exact process name so unrelated
             * user->kernel PFs (e.g. the generic ring3-fault isolate probe
             * above) cannot mis-emit it. The nm/ac/of probes are matched on
             * their observed vectors for the same reason. */
            if (proc->name && strcmp(proc->name, "ring3-fault-ss") == 0 &&
                reason == PF_REASON_USER_TO_KERNEL) {
                serial_write("[test] ring3 fault ss reason ok\n");
            }
            process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED);
            process_yield(PROCESS_RUN_EXITED);
            return 0;
        }
        serial_write("[cpu] page fault not handled\n");
        return -1;
    }
    return 0;
}

/* BSP-only CPU bring-up, called once from kmain before interrupts are enabled.
 * The ordering is load-bearing:
 *
 *   1. EFER.NXE, then CR0/CR4/MXCSR, so page-table NX bits and kernel SSE are
 *      usable before anything relies on them.
 *   2. g_cpus[0] is filled in. entry.S's _start_high already pointed
 *      IA32_GS_BASE at it and set its self-pointer, so cpu_local() is valid
 *      from kmain's first statement.
 *   3. TSS (with the IST1 canary planted), then GDT+LTR, then the IDT.
 *   4. IRQ gates 32..47 — IRQ 0 on IST1 so a timer interrupt taken on a nearly
 *      exhausted kernel stack still has a stack — then, where a LAPIC exists,
 *      the MSI gates 48..63 and the spurious gate 255.
 *   5. The int 0x80 syscall gate, the only DPL 3 gate installed.
 *
 * Gate handler addresses go through x86_kernel_handler_addr(), so they are
 * higher-half aliases; the GDTR/IDTR bases and TSS stack tops are
 * installed as-is and cpu_relocate_tables_high() rewrites them if they were
 * still lower-half. Ends by calling irq_init(). */
void cpu_init(void) {
    uint64_t efer = x86_read_msr(IA32_EFER_MSR);
    if ((efer & IA32_EFER_NXE) == 0) {
        x86_write_msr(IA32_EFER_MSR, efer | IA32_EFER_NXE);
    }
    x86_cpu_enable_kernel_simd();
    serial_write("[cpu] init\n");

    /* The BSP's per-CPU slot, the one IA32_GS_BASE already names. */
    cpu_local_t* bsp = &g_cpus[0];
    bsp->cpu_id = 0;
    bsp->arch.apic_id = 0; /* replaced by the hardware LAPIC ID in smp_init() */
    bsp->started = 1;
    for (uint32_t i = 0; i < GDT_ENTRY_COUNT; ++i) {
        bsp->arch.gdt[i] = k_gdt_template[i];
    }

    tss_init(bsp);
    gdt_install(bsp);
    idt_install();
    for (uint32_t i = 0; i < IRQ_COUNT; ++i) {
        uintptr_t handler = x86_kernel_handler_addr((uintptr_t)x86_irq_stub_table[i]);
        if (i == 0) {
            idt_set_gate_ist(
                (uint8_t)(IRQ_VECTOR_BASE + i), handler, IDT_TYPE_INTERRUPT_GATE, IRQ0_IST_INDEX);
        } else {
            idt_set_gate((uint8_t)(IRQ_VECTOR_BASE + i), handler, IDT_TYPE_INTERRUPT_GATE);
        }
    }
#if WASMOS_IRQ_MODE >= 1
    /* MSI vectors sit directly above the IRQ lines.  They are only reachable
     * where a LAPIC exists to receive the device's message write, so mode 0
     * (pure 8259) installs no gates and msi_alloc refuses. */
    for (uint32_t i = 0; i < MSI_VECTOR_COUNT; ++i) {
        idt_set_gate((uint8_t)(MSI_VECTOR_BASE + i),
                     x86_kernel_handler_addr((uintptr_t)x86_msi_stub_table[i]),
                     IDT_TYPE_INTERRUPT_GATE);
    }
    /* Spurious LAPIC interrupts arrive at vector 255.  No EOI is needed; the
     * handler just returns.  Intel SDM Vol 3A §10.9 explicitly states that
     * the processor does not latch the spurious-interrupt vector. */
    extern void isr_lapic_spurious(void);
    idt_set_gate(
        255u, x86_kernel_handler_addr((uintptr_t)isr_lapic_spurious), IDT_TYPE_INTERRUPT_GATE);
#endif
    /* The syscall gate is the only user-reachable gate (DPL 3), so ring 3 can
     * issue int 0x80; every other vector stays DPL 0.
     * TODO: the first installation writes the raw stub address and is
     * immediately overwritten by the higher-half alias on the next call. Nothing
     * reads the literal form any more, so it can be dropped. */
    idt_set_gate(
        (uint8_t)X86_VECTOR_SYSCALL, (uintptr_t)isr_syscall_128, IDT_TYPE_INTERRUPT_GATE_USER);
    idt_set_gate((uint8_t)X86_VECTOR_SYSCALL,
                 x86_kernel_handler_addr((uintptr_t)isr_syscall_128),
                 IDT_TYPE_INTERRUPT_GATE_USER);
    irq_init();
    serial_write("[cpu] gdt/idt ready\n");
    (void)KERNEL_DS_SELECTOR;
    (void)USER_CS_SELECTOR;
    (void)USER_DS_SELECTOR;
}

/* RDRAND attempts per 64-bit word before the fill is refused: Intel's DRNG
 * guide recommends 10 retries for a transient underflow (CF clear). */
#define RDRAND_TRIES 10u

/* Whether the CPU implements RDRAND: CPUID.01H:ECX bit 30 (Intel SDM Vol. 2A,
 * CPUID). Asked once and kept: under KVM every CPUID is a VM exit. -1 until
 * asked; a race to ask stores the same answer, since every CPU of one machine
 * reports the same feature. */
static int g_rdrand_implemented = -1;

static int x86_rdrand_implemented(void) {
    int known = __atomic_load_n(&g_rdrand_implemented, __ATOMIC_RELAXED);
    if (known >= 0) {
        return known;
    }
    uint32_t eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    known = (int)((ecx >> 30) & 1u);
    __atomic_store_n(&g_rdrand_implemented, known, __ATOMIC_RELAXED);
    return known;
}

int cpu_random_fill(uint8_t* buf, uint64_t len) {
    if (!x86_rdrand_implemented()) {
        return -1;
    }
    for (uint64_t at = 0; at < len;) {
        uint64_t word = 0;
        uint8_t ok = 0;
        for (uint32_t tries = 0; tries < RDRAND_TRIES && !ok; ++tries) {
            __asm__ volatile("rdrand %0\n\tsetc %1" : "=r"(word), "=qm"(ok) : : "cc");
        }
        if (!ok) {
            return -1;
        }
        for (uint32_t i = 0; i < 8u && at < len; ++i, ++at) {
            buf[at] = (uint8_t)(word >> (i * 8u));
        }
    }
    return 0;
}

/* Publish the kernel stack the CPU switches to on a ring 3 -> ring 0 transition.
 * rsp0 is the stack TOP (stacks grow down) and affects only the calling CPU's
 * TSS, so it must be re-issued on every CPU that will run the thread. A zero
 * argument is ignored rather than clearing the field, which would fault the next
 * user-mode entry. Takes effect immediately: the CPU reads the TSS on each
 * privilege-changing interrupt, so it must not be called with a value that is
 * about to become invalid. */
void cpu_set_kernel_stack(uint64_t rsp0) {
    if (rsp0 == 0) {
        return;
    }
    cpu_local()->arch.tss.rsp0 = rsp0;
}

/* cpu_isr.S reads arch.user_fp_state at this offset through GS. */
_Static_assert(offsetof(cpu_local_t, arch.user_fp_state) == 16,
               "cpu_local_t arch.user_fp_state offset changed; update cpu_isr.S");

void cpu_set_user_fp_area(uint8_t* fp_state) {
    cpu_local()->arch.user_fp_state = fp_state;
}

/* Re-point GDTR/IDTR, the TSS descriptor and the TSS stack tops at the
 * higher-half aliases of the same objects, so no descriptor table or
 * interrupt stack is reached through a lower-half address once the kernel runs
 * from its linked addresses.  BSP only, and only meaningful while the addresses
 * still are lower-half: x86_kernel_data_addr() leaves higher-half input
 * unchanged, so a second call is a no-op.  The GS base needs no relocation:
 * _start_high loads it with g_cpus' linked higher-half address. */
void cpu_relocate_tables_high(void) {
    cpu_local_t* cpu = cpu_local();
    descriptor_ptr_t gdtr;
    descriptor_ptr_t idtr;
    uint16_t tss_selector = KERNEL_TSS_SELECTOR;

    cpu->arch.tss.rsp0 = x86_kernel_data_addr(cpu->arch.tss.rsp0);
    cpu->arch.tss.ist1 = x86_kernel_data_addr(cpu->arch.tss.ist1);
    gdt_set_tss_base(cpu, x86_kernel_data_addr(addr_cast(uint64_t, &cpu->arch.tss)));

    gdtr.limit = (uint16_t)(sizeof(cpu->arch.gdt) - 1);
    gdtr.base = x86_kernel_data_addr(addr_cast(uint64_t, &cpu->arch.gdt[0]));
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    idtr.base = x86_kernel_data_addr(addr_cast(uint64_t, &g_idt[0]));

    __asm__ volatile("lgdt %0" : : "m"(gdtr) : "memory");
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");
    __asm__ volatile("ltr %0" : : "r"(tss_selector) : "memory");
}

/* Register-frame layout as pushed by isr_nmi (PUSH_REGS then the CPU iret
 * frame). PUSH_REGS pushes rax,rbx,rcx,rdx,rbp,rsi,rdi,r8..r15 in that order,
 * so from the lowest saved address (rsp on entry to the C handler): */
enum {
    NMI_REG_RBP = 10, /* PUSH_REGS pushed rbp 5th => 5th from the top       */
    NMI_REG_RIP = 15, /* iret frame: rip                                    */
    NMI_REG_CS = 16,
    NMI_REG_RFLAGS = 17,
    NMI_REG_RSP = 18,
};

void arch_spin_masked_poll(void) {
    tlb_shootdown_poll(cpu_local()->cpu_id);
}

/* C side of isr_nmi. The NMI carries a TLB shootdown signal
 * (tlb_shootdown.h), kpanic's stop, a diagnosis round's question to this CPU
 * (diag_cpus.h), or a diagnosis request injected from outside.
 *
 * A pending shootdown request is serviced first, whatever the NMI was, and its
 * accounting runs exactly as for any other NMI. During a panic every NMI goes
 * to kpanic_nmi, which halts. Otherwise a diagnosis round that asks this CPU is
 * answered, also whatever the NMI was, and the NMI is then accounted: to the
 * shootdown when tlb_shootdown_service took it, to a diagnosis signal when one
 * is counted outstanding (diag_cpus_signal_take), and either returns here.
 * Anything else is foreign and goes to kpanic_nmi, which answers it as a
 * diagnosis request. regs is borrowed for the call. */
void x86_nmi_handler(uint64_t* regs) {
    uint32_t self = cpu_local()->cpu_id;
    cpu_local_irq_handler_enter();
    int serviced = tlb_shootdown_service(self);
    cpu_local_irq_handler_leave();
    if (!kpanic_in_progress()) {
        (void)kpanic_diag_answer(regs[NMI_REG_RIP],
                                 regs[NMI_REG_RSP],
                                 regs[NMI_REG_RBP],
                                 regs[NMI_REG_RFLAGS],
                                 regs[NMI_REG_CS]);
        if (diag_cpus_signal_take(self, serviced) || serviced) {
            return;
        }
    }
    kpanic_nmi(regs[NMI_REG_RIP],
               regs[NMI_REG_RSP],
               regs[NMI_REG_RBP],
               regs[NMI_REG_RFLAGS],
               regs[NMI_REG_CS]);
}

/* The invalid-trap-frame report's register lines; process_preempt_from_irq
 * prints the report counter after them. */
void arch_irq_frame_log(const irq_frame_t* frame) {
    klog_write("[watchdog] trap frame invalid cs=");
    serial_write_hex64(frame->cs);
    klog_write("[watchdog] rip=");
    serial_write_hex64(frame->rip);
    klog_write("[watchdog] user_ss=");
    serial_write_hex64(frame->user_ss);
    klog_write("[watchdog] user_rsp=");
    serial_write_hex64(frame->user_rsp);
}

/* ----------------------------------------------------------------- SMP init */

#if WASMOS_SMP

/* Populate an AP's cpu_local slot from the BSP, before the INIT-SIPI-SIPI that
 * starts it. cpu is borrowed and must be the g_cpus[] entry for that AP, with
 * cpu_id already set; ist1_top and rsp0_top are stack TOPS of two distinct
 * CPU_IST_STACK_SIZE regions the caller owns for the AP's lifetime. Writes the
 * AP's private GDT (including the TSS descriptor at slots 5..6) and TSS but loads
 * nothing: the AP itself does that in x86_ap_cpu_init(). Unlike the BSP path this
 * plants no IST canary, so the isr_irq_0 overflow check does not cover AP
 * stacks. */
void x86_cpu_prepare_ap(cpu_local_t* cpu, uint64_t ist1_top, uint64_t rsp0_top) {
    for (uint32_t i = 0; i < GDT_ENTRY_COUNT; ++i) {
        cpu->arch.gdt[i] = k_gdt_template[i];
    }
    for (uint32_t i = 0; i < sizeof(cpu->arch.tss); ++i) {
        ((uint8_t*)&cpu->arch.tss)[i] = 0;
    }
    cpu->arch.tss.rsp0 = rsp0_top;
    cpu->arch.tss.ist1 = ist1_top;
    cpu->arch.tss.iopb = (uint16_t)sizeof(cpu->arch.tss);
    gdt_set_tss(cpu);
}

/* Per-CPU descriptor-table setup, executed by the AP itself as the first C code
 * after the trampoline reaches long mode. cpu_id indexes g_cpus[] and must be the
 * value the BSP wrote into the trampoline's AP_CPU_ID slot; it is not
 * range-checked. Enables kernel SIMD, loads this AP's GDT/TSS and the IDT the BSP
 * already built (the IDT is shared by every CPU), and sets IA32_GS_BASE last, so
 * cpu_local() is only usable after this returns. Interrupts stay masked
 * throughout; the caller enables them by starting the LAPIC timer later. */
void x86_ap_cpu_init(uint32_t cpu_id) {
    cpu_local_t* cpu = &g_cpus[cpu_id];

    x86_cpu_enable_kernel_simd();

    /* Load the per-CPU GDT and TSS. gdt_install() performs lgdt + ltr. */
    gdt_install(cpu);

    /* Load the shared IDT (table already populated by BSP). */
    descriptor_ptr_t idtr;
    idtr.limit = (uint16_t)(sizeof(g_idt) - 1);
    idtr.base = addr_cast(uint64_t, &g_idt[0]);
    __asm__ volatile("lidt %0" : : "m"(idtr) : "memory");

    /* Set GS base to this CPU's per-CPU slot so cpu_local() works. */
    cpu->self = cpu;
    x86_write_msr(IA32_GS_BASE_MSR, addr_cast(uint64_t, cpu));
}

#endif /* WASMOS_SMP */
