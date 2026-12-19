/* process_manager_errors.c -- how the process manager answers a refused spawn:
 * the one code a reply word carries, and the cause chain a reply with a
 * descriptor carries (docs/architecture/34-abi-idl-and-error-model.md,
 * Propagation policy; docs/architecture/09-process-and-ipc.md, Watched Spawn). */

#include "process_manager_internal.h"

int32_t pm_spawn_refusal(int rc, int32_t otherwise) {
    return WASMOS_ERR_DOMAIN_OF(rc) == WASMOS_ERR_DOMAIN_PROC_SPAWN ? rc : otherwise;
}

int32_t pm_spawn_error(wasmos_error_t* err, int rc, int32_t head, uint32_t origin) {
    int32_t code = pm_spawn_refusal(rc, head);
    if (WASMOS_ERR_DOMAIN_OF(rc) == WASMOS_ERR_DOMAIN_PROCESS) {
        wasmos_error_set(err, WASMOS_ERR_DOMAIN_PROCESS, WASMOS_ERR_CODE_OF(rc), 0u);
        wasmos_error_wrap(err, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), origin);
    } else {
        wasmos_error_set(err, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), origin);
    }
    return code;
}
