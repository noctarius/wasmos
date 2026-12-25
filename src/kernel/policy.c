/* policy.c - Authorization gate for privileged hardware actions.
 *
 * Maps a policy_action_t (port I/O, MMIO map, DMA buffer, IRQ control/route,
 * system control) onto the capabilities and spawn profile recorded for a
 * context in capability.c, and decides whether the action is allowed.
 * policy_authorize returns the verdict (0 allowed, -1 denied); policy_require
 * additionally kills the offending process on denial.  Default-deny: an unknown
 * action, an unconfigured context, or an out-of-window resource is refused. */
#include "policy.h"
#include "capability.h"
#include "ipc.h"
#include "irq.h"
#include "wasmos_status.h"
#include "process.h"
#include "serial.h"
#include "string.h"

typedef struct {
    const char* app_name;
    uint32_t irq_count;
    uint32_t irqs[2];
} irq_route_policy_t;

/* Fallback interrupt allowlist, consulted by name only for a context that has
 * no spawn profile; a context with one is decided by its profile's interrupt
 * list. Explicit and default-deny: holding CAP_IRQ_ROUTE is necessary but not
 * sufficient to route a specific interrupt. */
static const irq_route_policy_t g_irq_route_policy[] = {
    {"ata", 2u, {14u, 15u}},
    {"irq-route-allow", 1u, {1u, 0u}},
};

static int policy_irq_route_allows(uint32_t context_id, uint32_t irq_line) {
    if (context_id == IPC_CONTEXT_KERNEL) {
        return 1;
    }
    if (capability_spawn_profile_configured(context_id)) {
        return capability_irq_line_allowed(context_id, irq_line);
    }
    process_t* proc = process_find_by_context(context_id);
    if (!proc || !proc->name) {
        return 0;
    }
    for (uint32_t i = 0; i < (uint32_t)(sizeof(g_irq_route_policy) / sizeof(g_irq_route_policy[0]));
         ++i) {
        if (strcmp(proc->name, g_irq_route_policy[i].app_name) != 0) {
            continue;
        }
        for (uint32_t k = 0; k < g_irq_route_policy[i].irq_count; ++k) {
            if (g_irq_route_policy[i].irqs[k] == irq_line) {
                return 1;
            }
        }
        return 0;
    }
    return 0;
}

static const char* policy_action_name(policy_action_t action) {
    switch (action) {
    case POLICY_ACTION_IO_PORT:
        return "io.port";
    case POLICY_ACTION_MMIO_MAP:
        return "io.mmio";
    case POLICY_ACTION_DMA_BUFFER:
        return "dma.buffer";
    case POLICY_ACTION_IRQ_CONTROL:
        return "irq.control";
    case POLICY_ACTION_IRQ_ROUTE:
        return "irq.route";
    case POLICY_ACTION_SYSTEM_CONTROL:
        return "system.control";
    default:
        return "unknown";
    }
}

/* Enforcing form of policy_authorize: on denial it logs the action and the
 * offending process name and terminates that process (exit status
 * WASMOS_DENIED, reason PROC_EXIT_REASON_KILLED), so it normally DOES NOT
 * RETURN on the denied path — process_yield(PROCESS_RUN_EXITED) does not come
 * back.  The -1 return is reached only when no process backs the context, or
 * when the yield itself fails to take effect.
 *
 * Returns 0 when the action is allowed.  arg0 carries the action's resource (an
 * I/O port for POLICY_ACTION_IO_PORT, an IRQ line for POLICY_ACTION_IRQ_ROUTE)
 * and is ignored by the others. */
int policy_require(uint32_t context_id, policy_action_t action, uint32_t arg0) {
    if (policy_authorize(context_id, action, arg0) == 0) {
        return 0;
    }
    process_t* proc = process_find_by_context(context_id);
    serial_write("[permission] denied: ");
    serial_write(policy_action_name(action));
    serial_write(" from ");
    serial_write(proc && proc->name ? proc->name : "?");
    serial_write(" — killing process\n");
    if (proc) {
        process_set_exit(proc, WASMOS_DENIED, PROC_EXIT_REASON_KILLED);
        process_yield(PROCESS_RUN_EXITED);
    }
    return -1; /* only reached if process could not be killed */
}

/* Decides an action without side effects: 0 allowed, -1 denied.  An unrecognised
 * action is denied.
 *
 * Every action first requires the corresponding capability bit.  For
 * POLICY_ACTION_IO_PORT and POLICY_ACTION_MMIO_MAP a context WITHOUT a spawn
 * profile is then allowed outright — the capability alone carries it — while a
 * context with one is narrowed further by that profile's port window or MMIO
 * permission.  A port io.port does not allow is still allowed to a holder of
 * acpi.opregion when it lies outside that capability's deny-list
 * (capability_acpi_opregion_port_allowed).  POLICY_ACTION_IRQ_ROUTE additionally requires
 * POLICY_ACTION_IRQ_CONTROL and then a per-line check.  DMA_BUFFER,
 * IRQ_CONTROL and SYSTEM_CONTROL are capability-only.
 *
 * arg0 is the I/O port for IO_PORT and the IRQ line for IRQ_ROUTE; the other
 * actions ignore it. */
int policy_authorize(uint32_t context_id, policy_action_t action, uint32_t arg0) {
    switch (action) {
    case POLICY_ACTION_IO_PORT:
        if (capability_has(context_id, CAP_IO_PORT) &&
            (!capability_spawn_profile_configured(context_id) ||
             capability_io_port_allowed(context_id, (uint16_t)arg0))) {
            return 0;
        }
        return capability_acpi_opregion_port_allowed(context_id, (uint16_t)arg0) ? 0 : -1;
    case POLICY_ACTION_MMIO_MAP:
        if (!capability_has(context_id, CAP_MMIO_MAP)) {
            return -1;
        }
        if (!capability_spawn_profile_configured(context_id)) {
            return 0;
        }
        return capability_mmio_allowed(context_id) ? 0 : -1;
    case POLICY_ACTION_DMA_BUFFER:
        return capability_has(context_id, CAP_DMA_BUFFER) ? 0 : -1;
    case POLICY_ACTION_IRQ_CONTROL:
        return capability_has(context_id, CAP_IRQ_ROUTE) ? 0 : -1;
    case POLICY_ACTION_SYSTEM_CONTROL:
        return capability_has(context_id, CAP_SYSTEM_CONTROL) ? 0 : -1;
    case POLICY_ACTION_IRQ_ROUTE:
        if (policy_authorize(context_id, POLICY_ACTION_IRQ_CONTROL, 0) != 0) {
            return -1;
        }
        return policy_irq_route_allows(context_id, arg0) ? 0 : -1;
    default:
        return -1;
    }
}

int policy_authorize_io(uint32_t context_id, uint32_t port, uint32_t width) {
    if ((width != 1u && width != 2u && width != 4u) || port > 0xFFFFu ||
        port + width - 1u > 0xFFFFu) {
        return -1;
    }
    /* io.port answers for the port an access is addressed to; the ports a
     * wide access covers beyond it are not checked.
     * TODO(#972): a 16- or 32-bit access at a window's last port reaches up to
     * three ports past the window. */
    if (capability_has(context_id, CAP_IO_PORT) &&
        (!capability_spawn_profile_configured(context_id) ||
         capability_io_port_allowed(context_id, (uint16_t)port))) {
        return 0;
    }
    /* acpi.opregion answers per byte: AML may address any port, and a wide
     * access must not reach a denied one (a dword at 0xCFB covers 0xCFC). */
    for (uint32_t i = 0; i < width; ++i) {
        if (!capability_acpi_opregion_port_allowed(context_id, (uint16_t)(port + i))) {
            return -1;
        }
    }
    return 0;
}
