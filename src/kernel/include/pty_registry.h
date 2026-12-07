#ifndef WASMOS_PTY_REGISTRY_H
#define WASMOS_PTY_REGISTRY_H

/* pty_registry - which context owns each vt pseudo slot, as the vt reports it.
 *
 * A pseudo slot (docs/architecture/19-virtual-terminal.md, "Pseudo Slots")
 * belongs to the master that opened it, and only that master may pin a spawned
 * child to it: a child pinned to a slot reads that session's input and writes
 * into its window. The vt decides ownership; the process manager has to check
 * it while it spawns, and it may not wait on the vt to do so (AGENTS.md, no
 * synchronous request/reply). So the vt records each pseudo slot's owner here
 * when it opens the slot and forgets it when the slot closes, and the process
 * manager asks this table instead.
 *
 * Only the context that owns the console ring -- the vt -- records owners
 * (console_pty_owner_set, serial.c), and its entries go with its ring
 * (klog_release_ring), so a restarted vt starts from an empty table. The table
 * is a list with one entry per open pseudo slot and no fixed capacity. Every
 * call takes the registry's lock and may run on any CPU. */

#include <stdint.h>

/* Record `owner_context` as the owner of pseudo slot `slot`, for the vt
 * `registrar_context`; an owner of 0 forgets the slot. Returns 0,
 * WASMOS_ERR_KERNEL_PTY_FIXED_SLOT for slot < VT_CONSOLE_FIXED_SLOTS, or
 * WASMOS_NOMEM when the entry cannot be allocated. Forgetting a slot that has
 * no entry succeeds. */
int32_t pty_registry_set(uint32_t registrar_context, uint32_t slot, uint32_t owner_context);

/* Whether `requester_context` may pin a spawned child to `slot`: any fixed
 * slot (below VT_CONSOLE_FIXED_SLOTS) may be pinned as before; a slot past
 * them only by the context recorded as its owner. A slot with no entry -- one
 * the vt has not opened, or has closed -- may not be pinned, so a spawner
 * cannot claim the next slot number before its master opens it. */
int pty_registry_may_pin(uint32_t slot, uint32_t requester_context);

/* Forget every entry `registrar_context` recorded (its console ring is going). */
void pty_registry_release(uint32_t registrar_context);

/* Empty the table (host tests). */
void pty_registry_reset(void);

#endif
