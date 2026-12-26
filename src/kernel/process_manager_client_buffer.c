/* process_manager_client_buffer.c - the process manager's access to a
 * client's transfer buffer.
 *
 * A request to the process manager names a transfer buffer the requesting
 * client holds: a descriptor PM reads, or an area PM writes its answer into.
 * PM reaches it with the client's own authority, exactly as the client's
 * xfer_buffer_read / xfer_buffer_write host calls would
 * (docs/architecture/12-dma-transfers.md, "Copies"): the client owns the
 * object, or holds a borrow on it with the right the access needs. The range
 * is bounded by the object's own size, and the copy holds a frame reference on
 * every page it touches, so a release or the client's exit on another CPU
 * frees those frames only after the copy. */
#include "process_manager_internal.h"

/* The kernel side of a copy is a buffer the caller passed in `arg`. */
static void* pm_client_buffer_kernel_side(void* arg, uint32_t len) {
    (void)len;
    return arg;
}

int pm_client_buffer_size(uint32_t client_context, uint32_t buffer_id, uint32_t* out_size) {
    xfer_buffer_t desc = {0};
    int rc = xfer_buffer_describe(buffer_id, BUFFER_KIND_TRANSFER, client_context, &desc);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    *out_size = desc.size_bytes;
    return WASMOS_ERR_NONE;
}

/* The copy core takes the guest's i32 offset and length; a value above
 * INT32_MAX names no byte of any object. */
static int pm_client_buffer_range(uint32_t offset, uint32_t len) {
    return offset > (uint32_t)INT32_MAX || len > (uint32_t)INT32_MAX ? WASMOS_ERR_XFER_BUFFER_RANGE
                                                                     : WASMOS_ERR_NONE;
}

int pm_client_buffer_read(uint32_t client_context, uint32_t buffer_id, uint32_t offset,
                          uint32_t len, void* dst) {
    int rc = pm_client_buffer_range(offset, len);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    return xfer_buffer_copy_out(buffer_id,
                                client_context,
                                (int32_t)offset,
                                (int32_t)len,
                                pm_client_buffer_kernel_side,
                                dst);
}

int pm_client_buffer_write(uint32_t client_context, uint32_t buffer_id, uint32_t offset,
                           uint32_t len, const void* src) {
    int rc = pm_client_buffer_range(offset, len);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    /* The copy core only reads the kernel side of a copy-in. */
    return xfer_buffer_copy_in(buffer_id,
                               client_context,
                               (int32_t)offset,
                               (int32_t)len,
                               pm_client_buffer_kernel_side,
                               (void*)(uintptr_t)src);
}

int pm_client_buffer_read_caps_v2(uint32_t client_context, uint32_t buffer_id,
                                  uint32_t payload_size, pm_spawn_caps_t* caps) {
    /* The largest payload pm_caps_from_v2 accepts: every tail at its limit. */
    uint8_t payload[WASMOS_SPAWN_CAPS_V2_SIZE(
        WASMOS_REGION_LIMIT, PM_DMA_WINDOW_LIMIT, WASMOS_IRQ_GRANT_LIMIT)];

    if (payload_size < (uint32_t)sizeof(wasmos_spawn_caps_v2_t) ||
        payload_size > (uint32_t)sizeof(payload)) {
        return WASMOS_ERR_PROC_PM_BAD_CAPS;
    }
    if (pm_client_buffer_read(client_context, buffer_id, 0u, payload_size, payload) !=
        WASMOS_ERR_NONE) {
        return WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    }
    return pm_caps_from_v2(payload, payload_size, caps);
}

int pm_client_buffer_read_string(uint32_t client_context, uint32_t buffer_id, char* out,
                                 uint32_t out_len) {
    uint32_t size = 0;
    uint32_t len;
    int rc;

    if (out_len == 0u) {
        return WASMOS_ERR_XFER_BUFFER_INVALID_SIZE;
    }
    out[0] = '\0';
    rc = pm_client_buffer_size(client_context, buffer_id, &size);
    if (rc != WASMOS_ERR_NONE) {
        return rc;
    }
    len = out_len - 1u < size ? out_len - 1u : size;
    rc = pm_client_buffer_read(client_context, buffer_id, 0u, len, out);
    if (rc != WASMOS_ERR_NONE) {
        out[0] = '\0';
        return rc;
    }
    out[len] = '\0';
    return WASMOS_ERR_NONE;
}
