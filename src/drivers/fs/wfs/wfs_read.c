/* wfs_read.c - copy bytes out of an object's data.
 *
 * Authority: docs/WFS_WASMOS_FILE_SYSTEM.md §16, §9.
 */
#include "wfs_read.h"

#include "wfs_extent.h"

void wfs_read_init(wfs_read_ctx_t* ctx, const wfs_volume_t* vol, const struct wfs_object* obj,
                   const uint8_t* inline_data, uint64_t offset, uint8_t* dst, uint32_t len) {
    ctx->pc = WFS_READ_PC_START;
    ctx->vol = vol;
    ctx->obj = obj;
    ctx->inline_data = inline_data;
    ctx->offset = offset;
    ctx->dst = dst;
    ctx->len = len;
    ctx->sink_buffer = 0;
    ctx->sink_offset = 0u;
    ctx->direct_blocks = 0u;
    ctx->done = 0u;
    ctx->logical = 0u;
    ctx->physical = 0u;
    ctx->err = WASMOS_ERR_NONE;
    ctx->extent_started = 0u;
    ctx->extent.pc = WFS_EXTENT_PC_START;
}

void wfs_read_init_sink(wfs_read_ctx_t* ctx, const wfs_volume_t* vol, const struct wfs_object* obj,
                        const uint8_t* inline_data, uint64_t offset, int32_t buffer_id,
                        uint32_t dst_offset, uint32_t len) {
    wfs_read_init(ctx, vol, obj, inline_data, offset, 0, len);
    ctx->sink_buffer = buffer_id;
    ctx->sink_offset = dst_offset;
}

/* Deliver `len` bytes at `src` -- or zeroes, when `src` is NULL -- at the
 * cursor. Returns WASMOS_ERR_NONE or WASMOS_ERR_FS_BUFFER. */
static wasmos_error_code_t wfs_read_emit(wfs_read_ctx_t* ctx, const uint8_t* src, uint32_t len) {
    static const uint8_t k_zeroes[512];
    uint32_t i;

    if (ctx->sink_buffer == 0) {
        for (i = 0; i < len; ++i) {
            ctx->dst[ctx->done + i] = src ? src[i] : 0u;
        }
        return WASMOS_ERR_NONE;
    }
    if (src) {
        return wasmos_xfer_buffer_write(
                   ctx->sink_buffer, src, (int32_t)len, (int32_t)(ctx->sink_offset + ctx->done)) ==
                       0
                   ? WASMOS_ERR_NONE
                   : WASMOS_ERR_FS_BUFFER;
    }
    for (i = 0; i < len; i += (uint32_t)sizeof(k_zeroes)) {
        uint32_t n = len - i < (uint32_t)sizeof(k_zeroes) ? len - i : (uint32_t)sizeof(k_zeroes);
        if (wasmos_xfer_buffer_write(ctx->sink_buffer,
                                     k_zeroes,
                                     (int32_t)n,
                                     (int32_t)(ctx->sink_offset + ctx->done + i)) != 0) {
            return WASMOS_ERR_FS_BUFFER;
        }
    }
    return WASMOS_ERR_NONE;
}

int32_t wfs_read_task(void* user, uintptr_t* out_value) {
    wfs_read_ctx_t* ctx = (wfs_read_ctx_t*)user;
    wfs_block_t* b = wfs_ops_block();
    uint32_t block_size;
    uint32_t in_block;
    uint32_t chunk;
    const uint8_t* src;
    int32_t jr;

    (void)out_value;

    for (;;) {
        switch (ctx->pc) {
        case WFS_READ_PC_START:
            if (!ctx->vol || !ctx->obj || (!ctx->dst && ctx->sink_buffer == 0 && ctx->len != 0u)) {
                WFS_FAIL(ctx, WASMOS_ERR_FS_BAD_ARGS);
            }
            /* A directory's bytes are records. Handing them out as file content
             * would leak the on-disk layout to something that asked for a
             * file. */
            if (ctx->obj->type == WFS_TYPE_DIR) {
                WFS_FAIL(ctx, WASMOS_ERR_FS_IS_DIR);
            }

            /* Clamp to the object's end. A read starting at or past it delivers
             * nothing, which is how a reader learns where the object ends. */
            if (ctx->offset >= ctx->obj->size) {
                ctx->len = 0u;
                return WASMOS_WASM_TASK_COMPLETE;
            }
            if (ctx->obj->size - ctx->offset < (uint64_t)ctx->len) {
                ctx->len = (uint32_t)(ctx->obj->size - ctx->offset);
            }
            if (ctx->len == 0u) {
                return WASMOS_WASM_TASK_COMPLETE;
            }

            /* Inline content lives in the object record, so no block is read.
             * The decoded object cannot supply those bytes — the decode read
             * them as block numbers — so the caller passes them in. */
            if (ctx->obj->flags & WFS_OBJ_INLINE_DATA) {
                if (!ctx->inline_data) {
                    WFS_FAIL(ctx, WASMOS_ERR_FS_BAD_ARGS);
                }
                if (ctx->offset + ctx->len > WFS_INLINE_DATA_MAX) {
                    WFS_FAIL(ctx, WASMOS_ERR_FS_CORRUPT);
                }
                ctx->err = wfs_read_emit(ctx, ctx->inline_data + ctx->offset, ctx->len);
                if (ctx->err != WASMOS_ERR_NONE) {
                    return (int32_t)ctx->err;
                }
                ctx->done = ctx->len;
                return WASMOS_WASM_TASK_COMPLETE;
            }

            ctx->pc = WFS_READ_PC_MAP;
            continue;

        case WFS_READ_PC_MAP:
            if (ctx->done >= ctx->len) {
                return WASMOS_WASM_TASK_COMPLETE;
            }
            block_size = ctx->vol->super.block_size;
            ctx->logical = (ctx->offset + ctx->done) / block_size;

            ctx->extent.pc = WFS_EXTENT_PC_START;
            ctx->extent.vol = ctx->vol;
            ctx->extent.obj = ctx->obj;
            ctx->extent.logical = ctx->logical;
            ctx->extent.err = WASMOS_ERR_NONE;
            wfs_ops_task_reset(&ctx->extent_task);
            if (!wasmos_async_start(
                    wfs_ops_runtime(), &ctx->extent_task, wfs_extent_task, &ctx->extent)) {
                WFS_FAIL(ctx, WASMOS_ERR_FS_INTERNAL);
            }
            ctx->extent_started = 1u;
            ctx->pc = WFS_READ_PC_JOIN;
            continue;

        case WFS_READ_PC_JOIN:
            jr = 0;
            if (wasmos_wasm_coroutine_join(&ctx->extent_task, &jr) == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            ctx->extent_started = 0u;
            if (ctx->extent.err != WASMOS_ERR_NONE) {
                return (int32_t)ctx->extent.err;
            }

            block_size = ctx->vol->super.block_size;
            in_block = (uint32_t)((ctx->offset + ctx->done) % block_size);
            chunk = block_size - in_block;
            if (chunk > ctx->len - ctx->done) {
                chunk = ctx->len - ctx->done;
            }

            if (!ctx->extent.found) {
                /* A hole reads as zeroes (§9). A sparsely written object has
                 * ranges nothing maps, and they are content, not an error. */
                ctx->err = wfs_read_emit(ctx, 0, chunk);
                if (ctx->err != WASMOS_ERR_NONE) {
                    return (int32_t)ctx->err;
                }
                ctx->done += chunk;
                ctx->pc = WFS_READ_PC_MAP;
                continue;
            }
            ctx->physical = ctx->extent.physical;
            /* Whole blocks the extent maps contiguously go to the sink in one
             * request, bounded by what one request may carry. A partial block
             * -- the first or the last of a read -- is staged. */
            if (ctx->sink_buffer != 0 && in_block == 0u && ctx->len - ctx->done >= block_size &&
                wfs_block_direct_ready(b)) {
                uint32_t count = (ctx->len - ctx->done) / block_size;
                uint32_t max = wfs_block_direct_max_blocks(b);
                if (count > ctx->extent.run) {
                    count = ctx->extent.run;
                }
                if (count > max) {
                    count = max;
                }
                if (count > 0u) {
                    ctx->direct_blocks = count;
                    ctx->pc = WFS_READ_PC_DIRECT;
                    continue;
                }
            }
            ctx->pc = WFS_READ_PC_BLOCK;
            continue;

        case WFS_READ_PC_DIRECT:
            WFS_AWAIT(ctx,
                      wfs_block_read_direct_begin(b,
                                                  ctx->physical,
                                                  ctx->direct_blocks,
                                                  ctx->sink_buffer,
                                                  ctx->sink_offset + ctx->done),
                      WFS_READ_PC_DIRECT_DONE);
            /* fall through when no request could be sent; the take reports it */

        case WFS_READ_PC_DIRECT_DONE: {
            uint32_t moved = 0u;
            ctx->err = wfs_block_take_direct(b, &moved);
            if (ctx->err != WASMOS_ERR_NONE) {
                /* A refused direct read refuses the DESTINATION -- a server
                 * that may not map the buffer for DMA, or takes no transfer
                 * buffer at all -- not the blocks. The rest of the request is
                 * staged; a device that cannot read the blocks either fails
                 * there with its own reason. */
                ctx->err = WASMOS_ERR_NONE;
                wfs_block_direct_disarm(b);
                ctx->pc = WFS_READ_PC_BLOCK;
                continue;
            }
            if (moved > ctx->direct_blocks) {
                moved = ctx->direct_blocks;
            }
            ctx->done += moved * ctx->vol->super.block_size;
            ctx->pc = WFS_READ_PC_MAP;
            continue;
        }

        case WFS_READ_PC_BLOCK:
            WFS_AWAIT(ctx, wfs_block_read_begin(b, ctx->physical), WFS_READ_PC_COPY);
            /* fall through when the block was already staged */

        case WFS_READ_PC_COPY:
            ctx->err = wfs_block_take(b);
            if (ctx->err != WASMOS_ERR_NONE) {
                return (int32_t)ctx->err;
            }
            block_size = ctx->vol->super.block_size;
            in_block = (uint32_t)((ctx->offset + ctx->done) % block_size);
            chunk = block_size - in_block;
            if (chunk > ctx->len - ctx->done) {
                chunk = ctx->len - ctx->done;
            }
            src = wfs_block_data(b) + in_block;
            ctx->err = wfs_read_emit(ctx, src, chunk);
            if (ctx->err != WASMOS_ERR_NONE) {
                return (int32_t)ctx->err;
            }
            ctx->done += chunk;
            ctx->pc = WFS_READ_PC_MAP;
            continue;

        default:
            WFS_FAIL(ctx, WASMOS_ERR_FS_CORRUPT);
        }
    }
}
