/* kernel_ring3_probe_runtime.h - Ring-3 smoke-probe launcher declarations. */
#ifndef WASMOS_KERNEL_RING3_PROBE_RUNTIME_H
#define WASMOS_KERNEL_RING3_PROBE_RUNTIME_H

#include <stdint.h>

/* Spawn a ring-3 probe process under parent_pid, writing its pid to *out_pid.  Each loads
 * a small hand-assembled payload into a fresh user address space and starts it parked, so
 * the caller can wait on the pid.  All return 0 on success and -1 on a NULL out_pid, a
 * missing payload, a failed spawn, or a failed mapping. On failure the native and
 * thread-lifecycle probes may leave *out_pid holding the pid of a spawned-but-unusable
 * process; the fault probes below kill and reap theirs, so *out_pid then names no
 * process.
 *
 * kernel_ring3_spawn_native_probe runs a payload that exercises the normal syscall path;
 * kernel_ring3_spawn_thread_lifecycle_probe exercises ring-3 thread create/exit. */
int kernel_ring3_spawn_native_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_thread_lifecycle_probe(uint32_t parent_pid, uint32_t* out_pid);

/* Fault probes: each payload deliberately raises exactly one exception from ring 3 and
 * must therefore be killed by the kernel rather than exiting.  In order: a #PF on a null
 * read, a #PF on a null write, a #PF on an instruction fetch from a non-executable page,
 * then #UD, #GP, #DE, #DB, #BP, #OF, #NM, #SS and #AC. */
int kernel_ring3_spawn_fault_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_write_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_exec_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_ud_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_gp_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_de_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_db_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_bp_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_of_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_nm_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_ss_probe(uint32_t parent_pid, uint32_t* out_pid);
int kernel_ring3_spawn_fault_ac_probe(uint32_t parent_pid, uint32_t* out_pid);

/* aarch64 EL0 fault probes (the debug.el0_fault_test boot option): each payload
 * raises one synchronous exception class from EL0 that is neither an SVC nor a
 * translation or permission abort. `cls` names it: "udf" (undefined
 * instruction, EC 0x00), "brk" (EC 0x3C) or "pc" (a branch to a misaligned
 * address, EC 0x22). The process is named
 * "el0-fault-<cls>". Returns -1 for an unknown class, on x86_64, or on any
 * failure kernel_ring3_spawn_fault_probe reports. */
int kernel_ring3_spawn_el0_fault_probe(uint32_t parent_pid, const char* cls, uint32_t* out_pid);

#endif
