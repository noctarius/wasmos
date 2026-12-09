/* wasm3/trap.c - recovering a wasm3 guest store into a read-only window
 * (include/wasm3_trap.h). */

#include "wasm3_trap.h"

#include "cpu_local.h"
#include "klog.h"
#include "process.h"
#include "thread.h"

static thread_t* current_thread(void) {
    return cpu_local()->current_thread;
}

void wasm3_trap_push(wasm3_trap_ckpt_t* ckpt) {
    thread_t* t = current_thread();
    cpu_local_t* cpu = cpu_local();
    ckpt->prev = t ? t->wasm3_trap_ckpt : 0;
    ckpt->prev_hostcall_depth = t ? t->wasm3_hostcall_depth : 0;
    ckpt->irq_depth = cpu->irq_disable_depth;
    ckpt->fault_addr = 0;
    if (t) {
        t->wasm3_hostcall_depth = 0;
        t->wasm3_trap_ckpt = ckpt;
    }
}

void wasm3_trap_pop(wasm3_trap_ckpt_t* ckpt) {
    thread_t* t = current_thread();
    if (t && t->wasm3_trap_ckpt == ckpt) {
        t->wasm3_trap_ckpt = ckpt->prev;
        t->wasm3_hostcall_depth = ckpt->prev_hostcall_depth;
    }
}

void wasm3_hostcall_enter(void) {
    thread_t* t = current_thread();
    if (t) {
        t->wasm3_hostcall_depth++;
    }
}

void wasm3_hostcall_leave(void) {
    thread_t* t = current_thread();
    if (t && t->wasm3_hostcall_depth > 0) {
        t->wasm3_hostcall_depth--;
    }
}

/* Where a recovered fault resumes: on the faulting thread's stack, with the
 * interrupted context's flags, so the jump unwinds exactly the frames of the
 * m3_Call the checkpoint brackets. */
static __attribute__((noreturn, used)) void wasm3_trap_resume(void) {
    thread_t* t = current_thread();
    warp_longjmp(t->wasm3_trap_ckpt->jbuf);
}

uintptr_t wasm3_trap_fault(uint64_t addr, int is_write) {
    if (!is_write) {
        return 0;
    }
    thread_t* t = current_thread();
    if (!t || !t->wasm3_trap_ckpt || t->wasm3_hostcall_depth != 0) {
        return 0;
    }
    cpu_local_t* cpu = cpu_local();
    wasm3_trap_ckpt_t* ckpt = t->wasm3_trap_ckpt;
    if (cpu->irq_disable_depth != ckpt->irq_depth) {
        return 0;
    }
    process_t* proc = process_get(process_current_pid());
    if (!proc || proc->context_id == 0 ||
        !wasm3_addr_in_readonly_window(proc->pid, proc->context_id, addr)) {
        return 0;
    }
    ckpt->fault_addr = addr;
    return (uintptr_t)wasm3_trap_resume;
}
