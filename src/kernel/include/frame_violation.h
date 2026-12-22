/* frame_violation.h - who answers for a frame-allocator violation
 * (docs/architecture/06-memory-management.md, Frame Poisoning and Violations).
 *
 * The frame allocator (physmem.c) detects a double free, a pin of a free frame
 * and a reference-count overflow. Whether that halts the kernel or ends a
 * process depends on whom the CPU was serving when it happened; process.c
 * decides, physmem.c acts. */
#ifndef WASMOS_FRAME_VIOLATION_H
#define WASMOS_FRAME_VIOLATION_H

#include <stdint.h>

/* The pid of the process the calling CPU is serving -- a host call, an IPC
 * request, a fault, or a native service's call into the kernel -- or 0 when
 * the CPU runs on the kernel's own behalf: before any process runs, in the
 * scheduler or a context switch, inside an IRQ or NMI handler, while reaping
 * a process (whoever's call it runs in), in a kernel worker thread, or for a
 * process the kernel spawned itself (not from a package image) or marked
 * critical. Reads only per-CPU state and the current process, takes no lock,
 * so the allocator calls it with its own lock held. */
uint32_t process_frame_violation_culprit(void);

/* Ends process `pid` for a frame-allocator violation, with exit status
 * kernel.FRAME_VIOLATION and reason KILLED, as soon as it is at a safe point:
 * the kill takes effect when its current call into the kernel returns through
 * syscall_dispatch (process_frame_violation_kill_point), or when its thread
 * next leaves the CPU, whichever comes first. A ring-3 process never runs its
 * own code again; a native EL1 service (TODO(#175)) or a wasm3 guest, whose
 * host calls run in ring 0 without syscall_dispatch (TODO(#176)), runs on
 * until its thread leaves the CPU. Takes no lock that the allocator takes; a pid that is no
 * longer live is ignored. */
void process_frame_violation_kill(uint32_t pid);

/* The kill point on the return to process code: syscall_dispatch calls it
 * last, and when the current process has a frame violation pending its thread
 * leaves the CPU there for good. Returns otherwise. */
void process_frame_violation_kill_point(void);

#endif /* WASMOS_FRAME_VIOLATION_H */
