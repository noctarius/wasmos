/* fs_listing.h - a filesystem backend's side of FS_IPC_READDIR_REQ.
 *
 * fs-manager sends a backend a wasmos_fs_readdir_desc_t (wasmos_driver_abi.h)
 * followed by the mount-relative path of the directory to list, in a buffer
 * it lends READ, and reborrows the client's buffer to the backend WRITE. The
 * backend walks the directory and offers every entry, in its own stable order,
 * to fs_listing_add; the listing writes the lines that belong in this chunk
 * into the client's buffer and says when to stop. Then the backend answers
 * fs_listing_reply's three words in its FS_IPC_RESP, or fs_listing_status as
 * an FS_IPC_ERROR. abi/opcodes.yaml, FS_IPC_READDIR_REQ.
 *
 * On a completion channel (docs/architecture/33-completion-ports.md, "The
 * backend protocol") the listing goes into the request's result target: a
 * range of a buffer that starts at an offset (fs_listing_init_buffer, for an
 * ATTACHED or SLICE target) or memory of the backend's whose bytes the
 * completion carries inline (fs_listing_init_inline). The reply words are
 * the same three.
 *
 * A line is the entry's name, "/" for a directory or "/@" for a symbolic link,
 * and a '\n'. Both markers begin with '/', which no name can contain, so a name
 * ending in '@' is never taken for a link. Lines are
 * written whole: the first that does not fit ends the chunk, and the reply's
 * cursor makes the next request start with it. Entries before the request's
 * cursor are counted and skipped, so the cursor is a position in the
 * backend's order. Header-only and allocation-free; every call is made from
 * the backend's own loop. */
#ifndef WASMOS_FS_LISTING_H
#define WASMOS_FS_LISTING_H

#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos_driver_abi.h"

/* The longest name a line carries. Every backend's names fit: FAT long names
 * and WFS names are at most 255 bytes. */
#define FS_LISTING_NAME_MAX 255u

/* What an entry is, which decides the marker its line ends in. A file and a
 * directory are 0 and 1, so a boolean "is a directory" is a valid kind. */
enum {
    FS_LISTING_FILE = 0,
    FS_LISTING_DIR = 1,
    FS_LISTING_LINK = 2,
};

typedef struct {
    int32_t buffer;   /* the buffer the lines go into, when sink is NULL */
    uint32_t base;    /* where in it the first line goes */
    uint8_t* sink;    /* memory the lines go into instead, cap bytes; or NULL */
    uint32_t cap;     /* bytes this chunk may hold */
    uint32_t cursor;  /* entries to skip */
    uint32_t index;   /* entries offered so far */
    uint32_t bytes;   /* bytes written */
    uint32_t entries; /* entries written */
    uint8_t full;     /* an entry did not fit; the chunk ends before it */
    int32_t status;   /* WASMOS_ERR_NONE, or why the listing failed */
} fs_listing_t;

/* Read the request's descriptor from `buffer` (`size` bytes, lent by
 * fs-manager) and, after it, the path into `path` (`path_cap` bytes, NUL
 * appended; *out_path_len excludes it). The client's buffer must have been
 * lent to this backend with WRITE by the requester -- `requester_context`, the
 * owner of the request's source endpoint (wasmos_ipc_endpoint_owner), which is
 * fs-manager: a backend holds grants on buffers of every client fs-manager
 * relays for, and its own grant says nothing about whose a buffer is. Returns WASMOS_ERR_NONE with
 * the listing ready, or the code to answer with: FS_BAD_ARGS for a descriptor of another version, a
 * size it does not fit, or a capacity of 0; FS_PATH_TOO_LONG; FS_BUFFER when a read fails;
 * FS_NOT_LENT. */
static inline int32_t fs_listing_begin(fs_listing_t* l, int32_t buffer, int32_t size,
                                       int32_t requester_context, char* path, uint32_t path_cap,
                                       uint32_t* out_path_len) {
    wasmos_fs_readdir_desc_t desc;
    const uint32_t desc_size = (uint32_t)sizeof(desc);

    *l = (fs_listing_t){-1, 0u, 0, 0u, 0u, 0u, 0u, 0u, 0u, WASMOS_ERR_NONE};
    if (size < 0 || (uint32_t)size < desc_size || path_cap == 0u) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (wasmos_xfer_buffer_read(buffer, &desc, (int32_t)desc_size, 0) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    if (desc.version != FS_READDIR_DESC_VERSION || desc.out_cap == 0u ||
        desc.out_cap > (uint32_t)INT32_MAX || desc.path_len > (uint32_t)size - desc_size) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    if (desc.path_len >= path_cap) {
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    if (desc.path_len > 0u &&
        wasmos_xfer_buffer_read(buffer, path, (int32_t)desc.path_len, (int32_t)desc_size) != 0) {
        return WASMOS_ERR_FS_BUFFER;
    }
    path[desc.path_len] = '\0';
    if (requester_context <= 0 || wasmos_xfer_buffer_lent_by(desc.out_buffer_id,
                                                             requester_context,
                                                             WASMOS_BUFFER_GRANT_WRITE) != 0) {
        return WASMOS_ERR_FS_NOT_LENT;
    }
    l->buffer = desc.out_buffer_id;
    l->cap = desc.out_cap;
    l->cursor = desc.cursor;
    *out_path_len = desc.path_len;
    return WASMOS_ERR_NONE;
}

/* Set `l` up to write a chunk of at most `cap` bytes into `buffer` from
 * offset `base`, skipping the first `cursor` entries. The caller has checked
 * the buffer is lent to it with WRITE and that the range lies in it (a
 * channel's ATTACHED or SLICE target, wasmos_sys_chan_result_target). */
static inline void fs_listing_init_buffer(fs_listing_t* l, int32_t buffer, uint32_t base,
                                          uint32_t cap, uint32_t cursor) {
    *l = (fs_listing_t){buffer, base, 0, cap, cursor, 0u, 0u, 0u, 0u, WASMOS_ERR_NONE};
}

/* Set up `l` to write a chunk of at most `cap` bytes into `sink`, memory of
 * the caller's (a channel's INLINE target, whose bytes the completion
 * carries), skipping the first `cursor` entries. */
static inline void fs_listing_init_inline(fs_listing_t* l, uint8_t* sink, uint32_t cap,
                                          uint32_t cursor) {
    *l = (fs_listing_t){-1, 0u, sink, cap, cursor, 0u, 0u, 0u, 0u, WASMOS_ERR_NONE};
}

/* Offer the next entry in the backend's order. Returns 1 to go on with the
 * next entry, 0 once the chunk is complete or the listing failed (see
 * fs_listing_status). An entry whose line does not fit ends the chunk before
 * it; one that does not fit an empty chunk fails the listing with
 * FS_SPAN_TOO_SMALL, and a name longer than FS_LISTING_NAME_MAX with
 * FS_NAME. */
static inline int fs_listing_add(fs_listing_t* l, const char* name, uint32_t name_len, int kind) {
    char line[FS_LISTING_NAME_MAX + 3u];
    uint32_t n = 0;

    if (l->full || l->status != WASMOS_ERR_NONE) {
        return 0;
    }
    if (l->index < l->cursor) {
        l->index++;
        return 1;
    }
    if (name_len == 0u || name_len > FS_LISTING_NAME_MAX) {
        l->status = WASMOS_ERR_FS_NAME;
        return 0;
    }
    for (; n < name_len; ++n) {
        line[n] = name[n];
    }
    if (kind == FS_LISTING_DIR) {
        line[n++] = '/';
    } else if (kind == FS_LISTING_LINK) {
        line[n++] = '/';
        line[n++] = '@';
    }
    line[n++] = '\n';
    if (n > l->cap - l->bytes) {
        l->full = 1u;
        if (l->entries == 0u) {
            l->status = WASMOS_ERR_FS_SPAN_TOO_SMALL;
        }
        return 0;
    }
    if (l->sink) {
        for (uint32_t i = 0; i < n; ++i) {
            l->sink[l->bytes + i] = (uint8_t)line[i];
        }
    } else if (wasmos_xfer_buffer_write(
                   l->buffer, line, (int32_t)n, (int32_t)(l->base + l->bytes)) != 0) {
        l->status = WASMOS_ERR_FS_BUFFER;
        return 0;
    }
    l->bytes += n;
    l->entries++;
    l->index++;
    return 1;
}

/* WASMOS_ERR_NONE, or the code the backend answers the request with. */
static inline int32_t fs_listing_status(const fs_listing_t* l) {
    return l->status;
}

/* The FS_IPC_RESP words of a listing that succeeded: bytes written, entries
 * written, and the cursor to continue from -- 0 once the directory has been
 * listed to its end. */
static inline void fs_listing_reply(const fs_listing_t* l, int32_t* out_bytes, int32_t* out_entries,
                                    int32_t* out_next) {
    *out_bytes = (int32_t)l->bytes;
    *out_entries = (int32_t)l->entries;
    *out_next = l->full ? (int32_t)l->index : 0;
}

#endif
