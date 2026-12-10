/* kernel_boot_runtime.h - Boot-time integration test entry point. */
#ifndef WASMOS_KERNEL_BOOT_RUNTIME_H
#define WASMOS_KERNEL_BOOT_RUNTIME_H

#include "boot.h"

/* Re-home the firmware's boot_info and its blobs into kernel-owned memory addressed
 * through the higher-half alias, so no later kernel code depends on the low identity map.
 * *dst is a shallow copy of *src with the RSDP and boot-config blobs duplicated into
 * freshly allocated frames and the initfs pointer rebased onto its alias (no copy — the
 * shared higher-half window already covers it, provided the firmware placed it inside
 * that window).  Returns 0 on success, -1 on a NULL argument or a failed allocation, in
 * which case *dst may hold a partially rebuilt copy.  Records the RSDP's firmware
 * physical address for kernel_boot_rsdp_phys. */
int kernel_boot_build_bootinfo_shadow(const boot_info_t* src, boot_info_t* dst);

/* The physical address at which the firmware placed the RSDP, as the loader handed it
 * over, recorded by kernel_boot_build_bootinfo_shadow; 0 when no RSDP was handed over.
 * It names the RSDP and nothing more: the frames behind it may have been reclaimed
 * since, and its bytes live in the shadow's copy (boot_info->rsdp). */
uint64_t kernel_boot_rsdp_phys(void);

/* Strip PML4[0] from every live, non-idle process root and verify the result, so no user
 * address space keeps an identity window into physical memory.  Failures are logged, not
 * fatal.  Run once, after every early process exists. */
void kernel_boot_run_low_slot_sweep_diagnostic(void);

/* The bootstrap processor's terminal scheduler loop.  Does not return: it panics only
 * when not even the idle thread is dispatchable. */
void kernel_boot_run_scheduler_loop(void);

/* With the boot option debug.kpanic_stop_test=<mode>, make CPU 1 spin where it
 * takes no ordinary interrupt and panic, so a test can check that kpanic
 * captured that CPU: mode 1 spins with interrupts masked, mode 2 inside the
 * timer interrupt before it is ended. Does nothing without the option; without
 * a second online CPU, or for an unknown mode, it logs that and returns. Boot
 * CPU only, after smp_cpus_up. */
void kernel_boot_kpanic_stop_test(void);

/* With the boot option debug.exception_test=<vector>, raise that CPU exception
 * in ring 0 from a rip and rsp logged beforehand, so a test can check the
 * exception dump against them. x86_64 only, vectors 1 (#DB) and 5; for any
 * other vector or architecture it logs that and returns. Boot CPU only. */
void kernel_boot_exception_test(void);

/* With the boot option debug.tlb_shootdown_test=1, check that
 * paging_invalidate_range_all reaches every CPU: a reader pinned to each
 * started CPU but CPU 0 caches a translation of a kernel-half test page, the
 * page is remapped to a different frame and invalidated, and each reader
 * reads it again. Logs "[tlb-test] cpu=<n> read=<mark> new|stale" per reader
 * and "[tlb-test] done readers=<n> stale=<n>". Call once the CPUs are up. */
void kernel_boot_tlb_shootdown_test(uint32_t init_pid);

/* With the boot option debug.asid_test=1 on aarch64, check that a translation
 * cached under one root never answers under another: two roots map one
 * supervisor VA to different frames and the boot CPU reads it while switching
 * between them. Logs "[asid-test] done reads=<n> wrong=<n>". Elsewhere it logs
 * that it needs aarch64. */
void kernel_boot_asid_test(void);

/* With the boot option debug.el0_fault_test=all, spawn under `init_pid` one
 * EL0 fault probe per class kernel_ring3_spawn_el0_fault_probe knows, logging
 * "[el0-fault-test] <class> pid=<pid>" for each, so a test can check that every
 * class ends its process and nothing else. The probes are auto-reaped, so none
 * stays behind as a zombie. aarch64 only; on x86_64, whose
 * fault probes run in the ring-3 smoke suite, it logs that and returns. */
void kernel_boot_el0_fault_test(uint32_t init_pid);

/* With the boot option debug.leak_test=1, build and release address spaces --
 * with a cloned low slot, and with it stripped again -- and, on an x86_64 WARP
 * kernel, WARP ring-3 setups, a fixed number of times each, and log free
 * physical memory before and after each run ("[leak-test] <what>: cycles=N
 * before=B after=A"), then "[leak-test] done". Boot CPU only, before the other
 * CPUs start, so nothing else allocates while it measures. */
void kernel_boot_leak_test(void);

/* Mode 2's spin: called from each architecture's timer interrupt before the
 * interrupt is ended. Returns at once unless the test is armed in mode 2 and
 * this is CPU 1. */
void kernel_boot_kpanic_stop_test_tick(void);

#endif
