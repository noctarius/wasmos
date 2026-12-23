/* nlib_facade.c - see wasmos/nlib_facade.h. */
#include "wasmos/nlib_facade.h"

#include <stdlib.h>

#include "wasmos/api.h"

__attribute__((import_module(WASMOS_NLIB_IMPORT_MODULE),
               import_name(WASMOS_NLIB_RESUME_NAME))) int32_t
wasmos_nlib_import_resume(uint32_t fiber, uint64_t value, wasmos_nlib_reply_t* reply);

__attribute__((import_module(WASMOS_NLIB_IMPORT_MODULE),
               import_name(WASMOS_NLIB_ABANDON_NAME))) int32_t
wasmos_nlib_import_abandon(uint32_t fiber);

/* WASMOS_NLIB_CB_ARENA: a block of at least `bytes` from the link set's
 * allocator, never freed, as ((uint64_t)size << 32) | address; 0 when the
 * allocator has none. */
static uint64_t arena(uint64_t bytes) {
    if (bytes == 0u || bytes > 0x7FFFFFFFu) {
        return 0;
    }
    void* block = malloc((size_t)bytes);
    if (!block) {
        return 0;
    }
    wasmos_nlib_touch(block, (uint32_t)bytes);
    return (bytes << 32) | (uint64_t)(uintptr_t)block;
}

int32_t wasmos_nlib_drive(int32_t status, wasmos_nlib_reply_t* reply,
                          wasmos_nlib_dispatch_t dispatch) {
    while (status == WASMOS_NLIB_CALLBACK) {
        uint64_t value = 0;
        uint32_t fiber = reply->fiber;
        if (reply->callback == WASMOS_NLIB_CB_ARENA) {
            value = arena(reply->args[0]);
        } else {
            int32_t rc = dispatch ? dispatch(reply->callback, reply->args, &value)
                                  : WASMOS_ERR_NLIB_BAD_CALLBACK;
            if (rc != 0) {
                (void)wasmos_nlib_import_abandon(fiber);
                return rc;
            }
        }
        status = wasmos_nlib_import_resume(fiber, value, reply);
    }
    return status;
}
