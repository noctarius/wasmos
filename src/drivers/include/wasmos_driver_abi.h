/* wasmos_driver_abi.h - Shared IPC message type constants used by all drivers and services.
 *
 * The opcodes themselves are generated from abi/opcodes.yaml (included below);
 * that file is the authority for which subsystem owns which range and for the
 * per-opcode argument encodings.  Ranges are scoped to a protocol, not globally
 * unique: gfx reuses 0x200–0x2FF alongside the process manager, and font reuses
 * 0xA00–0xAFF alongside the network-adapter drivers, so a message type is only
 * meaningful together with the endpoint it was sent to.
 *
 * Within a subsystem, request/response pairs follow REQ = base, RESP = base+0x80,
 * and a subsystem that declares an error opcode puts it at the top of its own
 * range (0x1FF for chardev, 0x8BF for virtio-serial, ...).  Message fields
 * (type, request_id, source, destination, arg0..arg3) match the ipc_message_t
 * layout in the kernel. */
#ifndef WASMOS_DRIVER_ABI_H
#define WASMOS_DRIVER_ABI_H

#include <stdint.h>
#include "../../../abi/generated/c/wasmos_opcodes.h" /* generated opcode enums (abi/opcodes.yaml) */
#include "../../../abi/generated/c/wasmos_constants.h" /* generated value constants (abi/constants.yaml) */
#include "../../../abi/generated/c/wasmos_status.h" /* packed error codes (abi/errors.yaml) */
#include "wasmos/term_cell.h"                       /* the text cell of FBTEXT_IPC_BLIT grids */

/* Where a spawnable module's bytes come from: the kernel's built-in initfs
 * image, or a path served by the filesystem stack. */
enum { PROC_MODULE_SOURCE_INITFS = 0, PROC_MODULE_SOURCE_FS = 1 };

/* arg0 flags for PROC_IPC_SPAWN_PATH (request). */
#define PROC_SPAWN_PATH_FLAG_DETACH (1u << 0) /* skip ready-wait even for service/driver */
/* Reap the child's process slot automatically when it exits, instead of leaving
 * it as a zombie until a waiter consumes its status.  Orthogonal to DETACH
 * (which is about ready-gating at spawn): set this for fire-and-forget one-shot
 * children that nobody PROC_IPC_WAITs on (bus enumerators, boot self-tests, …).
 * Must NOT be set when the spawner will PROC_IPC_WAIT for the exit status. */
#define PROC_SPAWN_PATH_FLAG_AUTOREAP (1u << 1)
/* Controlling tty for a child whose manifest sets wants_tty, encoded as
 * (tty + 1) so that 0 keeps the previous behaviour: process-manager hands out
 * the next tty itself, round-robin.  Pinning matters when the spawner is the vt
 * creating a shell for one specific slot -- a round-robin number would put that
 * shell on some other slot's queue, where nothing reads it. */
#define PROC_SPAWN_PATH_TTY_SHIFT 2u
#define PROC_SPAWN_PATH_TTY_MASK 0xFu
#define PROC_SPAWN_PATH_TTY(tty)                                                                   \
    ((((uint32_t)(tty) + 1u) & PROC_SPAWN_PATH_TTY_MASK) << PROC_SPAWN_PATH_TTY_SHIFT)
#define PROC_SPAWN_PATH_TTY_OF(flags)                                                              \
    ((((uint32_t)(flags) >> PROC_SPAWN_PATH_TTY_SHIFT) & PROC_SPAWN_PATH_TTY_MASK))

/* Process-manager failure reasons: spawn paths use WASMOS_ERR_PROC_SPAWN_*
 * (domain 1), non-path PM IPC uses WASMOS_ERR_PROC_PM_* (domain 2), carried in
 * PROC_IPC_ERROR.arg1 so a failed op reports WHY. Codes are negative; decode
 * arg1 with wasmos_error_* / wasmos_strerror. (From wasmos_status.h, above.) */

/* Linear-memory overlay placement failures: the mapper returns
 * WASMOS_ERR_LINMEM_* (domain 3, see abi/errors.yaml /
 * abi/generated/c/wasmos_status.h). Codes are negative; decode the return value
 * with wasmos_error_* / wasmos_strerror. */

/* Filesystem failure reasons: the FAT backend returns WASMOS_ERR_FS_* (domain 4,
 * abi/errors.yaml) in FS_IPC_ERROR / FS_IPC_RESP arg0, so a failed FS op reports
 * WHY; fs-manager relays arg0 unchanged. Codes are negative; decode arg0 with
 * wasmos_error_* / wasmos_strerror. (From wasmos_status.h, included above.) */

/* Flags returned in arg1 of PROC_IPC_RESP for PROC_IPC_SPAWN_PATH.
 * Mirror of WASMOS_APP_FLAG_* in the kernel's wasmos_app.h. */
#define WASMOS_SPAWN_FLAG_DRIVER (1u << 0)
#define WASMOS_SPAWN_FLAG_SERVICE (1u << 1)
#define WASMOS_SPAWN_FLAG_APP (1u << 2)

/* --- Exec handlers and spawn brokers ---------------------------------------
 *
 * An "exec handler" is a rule that claims a workload: when something asks to run
 * a file, the process manager probes it (its leading bytes and its filename) and
 * offers it to the registered handlers in priority order. The handler that
 * matches names a "broker" -- a service that turns the file into an actual spawn
 * plan (see wasmos_broker_spawn_plan_request/response_t below). This is how
 * `#!`-style script dispatch works without the kernel knowing any format.
 *
 * All the length limits here include the trailing NUL where the field is a
 * `char` array, so the usable text is one byte shorter than the constant. */
#define WASMOS_BROKER_SPAWN_PLAN_VERSION 1u

#define WASMOS_SUBSYSTEM_TAG_LEN 8u
#define WASMOS_EXEC_HANDLER_NAME_LEN 32u
#define WASMOS_EXEC_MATCH_TEXT_LEN 32u
#define WASMOS_EXEC_MATCH_MAX_BYTES 16u
/* Nodes one match tree may hold. Small on purpose: this is a claim rule, not a
 * query language, and the evaluator bounds its recursion by the node count. */
#define WASMOS_EXEC_MATCH_MAX_NODES 16u

/* Node kinds of a match tree. The first three are leaves that test the probed
 * file; the last three are operators over other nodes in the same array.
 *  - PREFIX:    value.prefix[0..value_len) equals the file's leading bytes.
 *               Fails (rather than matching) when fewer bytes were probed.
 *  - EXTENSION: value.text[0..value_len) is a SUFFIX of the filename.
 *  - FILENAME:  value.text[0..value_len) equals the filename exactly.
 *  - AND / OR:  combine left_index and right_index.
 *  - NOT:       negates left_index only; right_index is unused. */
typedef enum {
    WASMOS_EXEC_MATCH_PREFIX = 0,
    WASMOS_EXEC_MATCH_EXTENSION = 1,
    WASMOS_EXEC_MATCH_FILENAME = 2,
    WASMOS_EXEC_MATCH_AND = 3,
    WASMOS_EXEC_MATCH_OR = 4,
    WASMOS_EXEC_MATCH_NOT = 5,
} wasmos_exec_match_kind_t;

/* One node of a match tree. The tree is a flat ARRAY and the operator kinds
 * refer to other nodes by index into that same array, not by pointer, so the
 * whole tree ships as one contiguous descriptor. Indices must be < node_count;
 * the registry validates the tree (bounds and cycles) before accepting it, so a
 * self-referential or out-of-range index is rejected at registration rather than
 * looping at match time. `value_len` is the used length of the active union arm
 * -- prefix[] for a PREFIX node, text[] for EXTENSION/FILENAME -- and is unused
 * by the operator kinds. */
typedef struct {
    wasmos_exec_match_kind_t kind;
    uint16_t left_index;
    uint16_t right_index;
    uint8_t value_len;
    union {
        uint8_t prefix[WASMOS_EXEC_MATCH_MAX_BYTES];
        char text[WASMOS_EXEC_MATCH_TEXT_LEN + 1];
    } value;
} wasmos_exec_match_node_t;

enum {
    WASMOS_BROKER_PLAN_KIND_NONE = 0,
    /* Broker resolved the guest workload to a built-in `.wap` path that PM
     * can later launch through the ordinary path-based spawn flow. */
    WASMOS_BROKER_PLAN_KIND_WAP_PATH = 1
};

/* What the process manager asks a broker: "here is a workload your handler
 * claimed -- how do I run it?". Sent as PROC_BROKER_IPC_SPAWN_PLAN_REQ with
 * arg0 = this struct's offset, arg1 = its byte length, arg2 = the buffer_id.
 *
 * Every *_offset is a byte offset into that ONE transfer buffer, which PM owns
 * and lends the broker READ|WRITE for the round trip; none of them is a pointer,
 * and none is valid after PM revokes the borrow. The workload's own bytes sit at
 * blob_offset (always 0) for blob_size bytes, and the strings are laid out in a
 * tail past the struct. String lengths EXCLUDE any NUL.
 *
 * The three tags identify the negotiation rather than the file: request_tag is
 * the handler's protocol tag, runtime_tag the runtime it asks for, broker_name
 * the broker being addressed. Each is WASMOS_SUBSYSTEM_TAG_LEN + 1 bytes, i.e.
 * up to 8 characters plus a NUL. spawn_flags carries the WASMOS_SPAWN_FLAG_*
 * classification of the workload. */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t spawn_flags;
    uint32_t blob_offset;
    uint32_t blob_size;
    uint32_t path_offset;
    uint32_t path_len;
    uint32_t args_offset;
    uint32_t args_len;
    uint32_t handler_name_offset;
    uint32_t handler_name_len;
    char request_tag[9];
    char runtime_tag[9];
    char broker_name[9];
} wasmos_broker_spawn_plan_request_t;

/* The broker's answer, written back into the SAME buffer the request arrived in
 * and reported by PROC_BROKER_IPC_SPAWN_PLAN_RESP (arg0 = offset, arg1 = size).
 * Writing it requires the WRITE half of the borrow PM granted.
 *
 * plan_kind selects how to read the rest: WAP_PATH means host_path_* names an
 * executable PM launches through its ordinary path-based spawn, with
 * host_args_* (an argument list: each argument NUL-terminated, the length
 * counting every byte) as its arguments, REPLACING the original ones. NONE means the broker
 * declined, and the remaining fields carry nothing. The offsets are into the
 * shared buffer, on the same terms as the request. PM validates the whole plan
 * (including that the tags match the handler it asked) before acting on it, so a
 * malformed plan fails the spawn rather than being partially applied. */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t plan_kind;
    uint32_t plan_flags;
    uint32_t host_path_offset;
    uint32_t host_path_len;
    uint32_t host_args_offset;
    uint32_t host_args_len;
    char request_tag[9];
    char runtime_tag[9];
} wasmos_broker_spawn_plan_response_t;

#define WASMOS_SUBSYSTEM_REGISTER_BROKER_DESC_VERSION 1u

/* A service registering itself as a spawn broker: "send me
 * PROC_BROKER_IPC_SPAWN_PLAN_REQ for workloads tagged request_tag". Staged in a
 * transfer buffer, like svc_register_desc_t.
 *
 * The three booleans describe how the process manager must treat a process this
 * broker plans, and are recorded on that process rather than on the broker:
 *  - uses_wasm_payload: the workload is a WASM module, not a native ELF.
 *  - needs_runtime_lock: the kernel takes the global runtime lock around every
 *    entry call into that process, because its execution engine is not
 *    re-entrant across CPUs.
 *  - gates_ready_for_services: a spawn of a service/driver through this broker
 *    waits for the child's ready notification instead of returning immediately.
 * `flags` is reserved. The registration is tied to the registering context and
 * is dropped when that context exits. */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t broker_endpoint;
    uint32_t flags;
    uint8_t uses_wasm_payload;
    uint8_t needs_runtime_lock;
    uint8_t gates_ready_for_services;
    uint8_t reserved0;
    char request_tag[WASMOS_SUBSYSTEM_TAG_LEN + 1];
    char runtime_tag[WASMOS_SUBSYSTEM_TAG_LEN + 1];
    char broker_name[WASMOS_SUBSYSTEM_TAG_LEN + 1];
} wasmos_subsystem_broker_register_desc_t;

#define WASMOS_EXEC_HANDLER_REGISTER_DESC_VERSION 1u

/* One claim rule a broker registers: "offer me anything matching this tree".
 * The match tree itself is NOT in this struct -- node_count nodes follow the
 * descriptor in the same buffer, and root_index selects which of them is the
 * tree's root (it need not be 0).
 *
 * priority orders competing handlers: the highest wins, and ties are broken by
 * the lexicographically smaller handler_name, so the outcome is deterministic
 * rather than registration-order dependent. max_probe_bytes is how many leading
 * bytes of a candidate file the process manager must read before evaluating the
 * tree; a PREFIX node whose value is longer than that can never match, so the
 * registry validates the two against each other and rejects the mismatch.
 * request_tag names the subsystem/broker this handler dispatches to. */
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t priority;
    uint32_t max_probe_bytes;
    uint32_t node_count;
    uint32_t root_index;
    char request_tag[WASMOS_SUBSYSTEM_TAG_LEN + 1];
    char handler_name[WASMOS_EXEC_HANDLER_NAME_LEN + 1];
} wasmos_exec_handler_register_desc_t;

/* Service-name and class-name capacities, both INCLUDING the terminating NUL.
 * WASMOS_SVC_NAME_MAX also fixes the byte length of svc_register_desc_t's v1
 * prefix, so changing it breaks the length-based v1/v2 discrimination below;
 * WASMOS_SVC_CLASS_MAX must stay equal to the kernel's SVC_CLASS_NAME_MAX. */
#define WASMOS_SVC_REGISTER_DESC_VERSION 2u
#define WASMOS_SVC_NAME_MAX 36u
#define WASMOS_SVC_CLASS_MAX 16u /* incl. NUL; keep == SVC_CLASS_NAME_MAX */

/* Register descriptor written to the xfer buffer for SVC_IPC_REGISTER_DESC_REQ.
 * Extensible: bump WASMOS_SVC_REGISTER_DESC_VERSION and append fields.  Mirror
 * this layout in any non-C binding that registers services.  v2 appended the
 * class/instance fields; PM accepts a v1-length descriptor (no class) for
 * back-compat by checking the byte length, not just the version. */
typedef struct {
    uint32_t version;               /* = WASMOS_SVC_REGISTER_DESC_VERSION */
    uint32_t service_endpoint;      /* endpoint clients send requests to */
    uint32_t flags;                 /* WASMOS_SVC_FLAG_* */
    char name[WASMOS_SVC_NAME_MAX]; /* NUL-terminated service name */
    /* v2+ (present iff the descriptor byte length covers these fields): */
    uint32_t instance;                     /* provider instance index within the class */
    char class_name[WASMOS_SVC_CLASS_MAX]; /* NUL-term; "" = no class */
} svc_register_desc_t;

/* Name-subscription descriptor for SVC_IPC_SUBSCRIBE_NAME_REQ, written by the
 * subscriber into its own transfer buffer. (notify_endpoint, cookie) is the
 * subscription's key and the cookie comes back in every SVC_IPC_NAME_EVENT;
 * notify_endpoint must belong to the subscriber. Extensible: bump the version
 * and append fields. */
#define WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION 1u
typedef struct {
    uint32_t version;               /* = WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION */
    uint32_t notify_endpoint;       /* where SVC_IPC_NAME_EVENT is delivered */
    uint32_t cookie;                /* subscriber's tag, echoed in event arg1 */
    char name[WASMOS_SVC_NAME_MAX]; /* NUL-terminated service name */
} svc_name_subscribe_desc_t;

/* svc_register_desc_t::flags. Unknown bits are masked off by the process
 * manager rather than refused, so an older kernel accepts a descriptor from a
 * newer service.
 *
 * WANTS_SHUTDOWN opts the service into the orderly shutdown sequence
 * (WASMOS_IPC_SHUTDOWN_REQ). It is opt-IN because the sequence is SEQUENTIAL --
 * a participant may need the services beneath it while it quiesces, so they are
 * notified one at a time in reverse spawn order -- and every participant that
 * has nothing to persist would otherwise cost the machine its deadline for
 * nothing. Declare it when something the service holds must reach a device
 * before power is cut; leave it clear otherwise, which is the vast majority. */
#define WASMOS_SVC_FLAG_WANTS_SHUTDOWN 0x1u
#define WASMOS_SVC_FLAG_MASK 0x1u

/* v1 descriptor length: fields up to and including name/class, no flags use. */
#define WASMOS_SVC_REGISTER_DESC_V1_BYTES (3u * (uint32_t)sizeof(uint32_t) + WASMOS_SVC_NAME_MAX)

/* One resolved provider returned by SVC_IPC_LOOKUP_CLASS_REQ (wire layout;
 * matches service_class_provider_t). */
typedef struct {
    uint32_t instance;
    uint32_t endpoint;
    uint32_t pid;
} svc_class_entry_t;

/* Virtual class FS backends register under. Class instances must be unique per
 * provider, so backends encode (kind, unit) into the registry instance while
 * still reporting the plain kind over FSMGR_IPC_BACKEND_INFO_RESP arg0. */
#define FSMGR_BACKEND_CLASS "fs.backend"

/* Backend kinds fs-manager distinguishes, on the axis of WHAT A BACKEND SITS ON:
 * BLOCK is served from a block device, PSEUDO from anything else -- initfs,
 * tmpfs and sysfs, all of them PSEUDO rather than a value each.
 * That is the whole of it -- a kind says nothing about WHICH filesystem
 * is served (that is the backend's FS_TYPE_*, reported in
 * FSMGR_IPC_BACKEND_INFO_RESP arg1) and nothing about WHICH volume it is.
 *
 * BLOCK in particular is not "the volume the system booted from": one backend
 * registers per mounted volume, so several report it in an ordinary boot.
 * Reading it as the boot volume is what made `mount` name every volume after
 * FAT and made the root filesystem depend on registration order. Identify a
 * mount by its mount name and a filesystem by its FS_TYPE_*. */
enum { FSMGR_BACKEND_BLOCK = 1, FSMGR_BACKEND_PSEUDO = 2 };

/* Pack a (kind, unit) pair into the single class-registry instance index a
 * provider registers under, since two backends of the same kind on different
 * units would otherwise collide. `unit` is truncated to its low 8 bits and
 * `kind` occupies the bits above, so this is not reversible for a unit >= 256.
 * The plain kind is still reported separately over FSMGR_IPC_BACKEND_INFO_RESP
 * arg0 -- consumers that only care which kind a backend is read that rather than
 * unpacking this. */
#define FSMGR_BACKEND_INSTANCE(kind, unit) ((((uint32_t)(kind)) << 8) | ((uint32_t)(unit) & 0xFFu))

/* Console ring (klog_register_ring) record layout.  Each wasmos_ringbuf record
 * is a VT_CONSOLE_RECORD_SLOT_BYTES slot number, little-endian, followed by up
 * to VT_CONSOLE_RECORD_TEXT_MAX bytes of text: slot VT_CONSOLE_SLOT_KLOG is
 * kernel log, any other value is the console output of a process whose
 * controlling slot (process_t.ctty, 32 bits) it is.  A record is published whole
 * or not at all, so the consumer never sees a slot number without its text.
 * The kernel writes records with vt_console_record_encode and the vt reads the
 * slot with vt_console_record_slot; neither spells the layout out itself.
 * docs/architecture/19-virtual-terminal.md, "Output routing". */
#define VT_CONSOLE_SLOT_KLOG 0u
/* vt-0 (GUI) .. vt-3 exist for the vt's lifetime; every slot past them is a
 * pseudo slot opened by a master (docs/architecture/19-virtual-terminal.md,
 * "Pseudo Slots"), whose owner the kernel records (pty_registry.h). */
#define VT_CONSOLE_FIXED_SLOTS 4u
#define VT_CONSOLE_RECORD_SLOT_BYTES 4u
#define VT_CONSOLE_RECORD_TEXT_MAX 255u
#define VT_CONSOLE_RECORD_MAX (VT_CONSOLE_RECORD_SLOT_BYTES + VT_CONSOLE_RECORD_TEXT_MAX)

/* Fill `record` (VT_CONSOLE_RECORD_MAX bytes) with `slot` and the first
 * min(text_len, VT_CONSOLE_RECORD_TEXT_MAX) bytes of `text`.  Returns the
 * record's length; the text bytes it took are that length minus
 * VT_CONSOLE_RECORD_SLOT_BYTES. */
static inline uint32_t vt_console_record_encode(uint8_t* record, uint32_t slot, const char* text,
                                                uint32_t text_len) {
    if (text_len > VT_CONSOLE_RECORD_TEXT_MAX) {
        text_len = VT_CONSOLE_RECORD_TEXT_MAX;
    }
    record[0] = (uint8_t)slot;
    record[1] = (uint8_t)(slot >> 8);
    record[2] = (uint8_t)(slot >> 16);
    record[3] = (uint8_t)(slot >> 24);
    for (uint32_t i = 0; i < text_len; ++i) {
        record[VT_CONSOLE_RECORD_SLOT_BYTES + i] = (uint8_t)text[i];
    }
    return VT_CONSOLE_RECORD_SLOT_BYTES + text_len;
}

/* The slot number of a record of at least VT_CONSOLE_RECORD_SLOT_BYTES bytes. */
static inline uint32_t vt_console_record_slot(const uint8_t* record) {
    return (uint32_t)record[0] | ((uint32_t)record[1] << 8) | ((uint32_t)record[2] << 16) |
           ((uint32_t)record[3] << 24);
}

/* One cell in a shared FBTEXT_IPC_BLIT grid buffer: the text cell every
 * renderer draws (wasmos/term_cell.h, 16 bytes), the same type as the
 * framebuffer driver's fbtext_cell_t and the VT's vt_cell_t, so both sides
 * copy grids without per-cell conversion. */
typedef wasmos_term_cell_t fbtext_blit_cell_t;

/* Optional abilities a framebuffer driver reports. A driver on a fixed UEFI GOP
 * framebuffer has neither: the mode was chosen before the kernel ran and cannot
 * be changed or enumerated. A client must therefore treat a mode change as
 * something to ask for, not something to assume. */
enum { FBTEXT_CAP_SET_RESOLUTION = 1u << 0, FBTEXT_CAP_QUERY_MODES = 1u << 1 };

/* Serial driver subscription: a client (the vt service) registers to receive
 * COM1 RX bytes as VT_IPC_SERIAL_INPUT_REQ pushes.  Mirrors the keyboard
 * driver's subscribe/notify pattern. */

/* Terminal input mode: a BIT MASK, not an enumeration of three modes. RAW is the
 * value 0, i.e. the absence of both flags, so it cannot be tested with `&` --
 * check for the flags instead. CANONICAL buffers input into lines and delivers
 * it on a newline; ECHO writes typed characters back to the screen. The two are
 * independent, and a client that wants classic line editing sets both. */
enum { VT_INPUT_MODE_RAW = 0, VT_INPUT_MODE_CANONICAL = 1 << 0, VT_INPUT_MODE_ECHO = 1 << 1 };

/* Hardware-access capabilities a driver's manifest requests and device-manager
 * grants. These say which KINDS of access a driver may perform; the specific
 * ports, windows and lines it gets come from its spawn profile
 * (wasmos_spawn_caps_v2_t below), so holding a bit here is necessary but not
 * sufficient to touch any particular resource. */
enum {
    DEVMGR_CAP_IO_PORT = 1 << 0,
    DEVMGR_CAP_MMIO_MAP = 1 << 1,
    DEVMGR_CAP_IRQ = 1 << 2,
    DEVMGR_CAP_DMA = 1 << 3,
    /* Not an access kind: the profile names the PCI function its device sits
     * at (wasmos_spawn_dma_caps_t.pci_function), which the kernel quiesces
     * when the process ends -- bus mastering, MSI and INTx off -- before it
     * recycles any frame the device could still write. */
    DEVMGR_CAP_PCI_FUNCTION = 1 << 4
};

/* Generic hardware-RNG service protocol (virtual class "hrng"). Backend-neutral:
 * any entropy source (virtio-rng, RDRAND, ...) registers under class "hrng" and
 * speaks this. A client stages an output buffer via the xfer/FS-buffer API and
 * asks the provider to fill up to `len` bytes of entropy into it; libc layers
 * random-int / random-byte-array helpers on top of GET_BYTES. */

/* Status codes are the packed hrng domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_HRNG_*. */

/* Largest single GET_BYTES request the provider fills in one round-trip (its DMA
 * pool is one page). Clients wanting more loop. */
#define HRNG_MAX_BYTES_PER_REQ 4096u

/* Named-port protocol of the virtio console driver (service name
 * "virtio-serial"; the virtio_serial opcodes in abi/opcodes.yaml,
 * docs/architecture/21-virtual-input-testing-via-virtio-serial.md). Every
 * request names one of these descriptors in a transfer buffer the client owns
 * and has lent to the driver: arg0 = buffer_id, arg1 = byte offset of the
 * descriptor, arg2 = sizeof(virtio_serial_request_t). The bytes an operation
 * moves sit in the same buffer at data_offset:
 *   OPEN   the port name, data_len bytes without a NUL; handle is 0;
 *   READ   room for data_len received bytes;
 *   WRITE  data_len bytes to send;
 *   CLOSE  nothing (data_offset and data_len are 0).
 * The descriptor and the data range lie inside the buffer (BAD_REQUEST
 * otherwise). The driver reads the descriptor once, when it takes the request
 * off its queue -- some time after the send -- so the descriptor's bytes stay
 * unchanged until the reply arrives, and two requests in flight together use
 * two descriptors; the data range stays the driver's until the reply too.
 * Failures are the packed vserial domain in abi/errors.yaml
 * (WASMOS_ERR_VSERIAL_*). */
#define VIRTIO_SERIAL_REQUEST_VERSION 1u
/* The longest port name OPEN matches. A port the device names with more bytes
 * cannot be opened. */
#define VIRTIO_SERIAL_NAME_MAX 248u

typedef struct {
    uint32_t version;     /* VIRTIO_SERIAL_REQUEST_VERSION */
    uint32_t handle;      /* from OPEN's reply; 0 in an OPEN */
    uint32_t flags;       /* 0: no flag is defined */
    uint32_t data_offset; /* byte offset of the operation's bytes in the buffer */
    uint32_t data_len;    /* byte count at data_offset (see above) */
} virtio_serial_request_t;
_Static_assert(sizeof(virtio_serial_request_t) == 20, "virtio_serial_request_t is 20 bytes");

/* Status codes are the packed net domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_NET_*. */

/* Socket control-plane constants. Socket payload is never carried by IPC:
 * SOCKET_OPEN arg0=descriptor buffer_id, arg1=descriptor borrow_id,
 * arg2=descriptor bytes, arg3=0. The descriptor transfers persistent grants
 * for the client-owned TX/RX SPSC rings, while TX/RX_NOTIFY are
 * empty-to-non-empty doorbells. */
/* Datagram ring records carry endpoint metadata as well as payload. A client
 * writes destination fields for an unconnected sendto; RX records contain the
 * source fields supplied by lwIP. Connected sockets may leave destination at
 * zero and use their connected peer.  The record version and flag bits are
 * generated; see abi/constants.yaml. */

/* Header of one datagram record inside a UDP socket ring, immediately followed
 * by payload_bytes of payload. The ring's own 4-byte length prefix (see
 * wasmos_ringbuf_write_record) covers this header plus that payload, so a reader
 * takes one record and finds the header at its front.
 *
 * addr_v4 and port are NETWORK byte order. On a TX record they are the
 * destination and are only read when NET_UDP_DATAGRAM_FLAG_DESTINATION is set in
 * `flags`; without it a connected socket sends to its connected peer. On an RX
 * record they are the source lwIP reported and the flag is not meaningful. */
typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t flags;
    uint32_t addr_v4;
    uint16_t port;
    uint16_t payload_bytes;
} net_udp_datagram_record_v1_t;

/* What a client hands the network stack to open a socket: the whole data plane,
 * described once. `bytes` is the descriptor's own length, which is what lets the
 * stack accept a shorter (older) descriptor; `family` is NET_SOCKET_AF_*, `type`
 * is NET_SOCKET_STREAM, _DGRAM or _RAW, and `flags` carries
 * NET_SOCKET_OPEN_FLAG_*.
 *
 * The two ring triples are the point of the descriptor. The CLIENT owns both
 * rings and lends them to the stack, so the ids here transfer PERSISTENT grants
 * that outlive the open call -- unlike the borrows that accompany a single
 * request. tx_* is the client-to-network direction, rx_* the reverse, and each
 * *_bytes is the whole region size (header + capacity), not the capacity alone.
 * Payload never travels by IPC afterwards: TX/RX_NOTIFY are only doorbells. */
typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t bytes;
    uint32_t family;
    uint32_t type;
    uint32_t stack_id;
    uint32_t flags;
    uint32_t tx_buffer_id;
    uint32_t tx_borrow_id;
    uint32_t tx_bytes;
    uint32_t rx_buffer_id;
    uint32_t rx_borrow_id;
    uint32_t rx_bytes;
    /* SNI / certificate-verification hostname for a TLS stream socket (milestone
     * C). sni_len is the byte count (<= NET_SOCKET_SNI_MAX - 1, not NUL
     * terminated in-band); 0 for plain TCP and UDP. */
    uint16_t sni_len;
    uint8_t sni[NET_SOCKET_SNI_MAX];
} net_socket_open_descriptor_v1_t;

/* Interface-address record for NET_IPC_IFADDR_ADD/DEL/LIST. ADD carries one
 * record in a borrowed xfer buffer (arg0=buffer_id, arg1=borrow_id,
 * arg2=bytes); LIST fills an array of these into a client buffer and returns
 * the count in the reply arg0. All IPv4 words are network byte order.  The
 * record version is generated; see abi/constants.yaml. */

typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t if_index;
    uint32_t addr_v4;
    uint32_t netmask_v4;
    uint32_t gateway_v4;
    uint32_t flags; /* bit0: link up, bit1: administratively up */
} net_ifaddr_record_v1_t;

/* net_ifaddr_record_v1_t.flags are generated (see abi/constants.yaml). LINK_UP
 * is the carrier the driver observes; ADMIN_UP is the configured intent. They
 * are independent, so an interface can be administratively up with no cable,
 * and traffic requires both. */

/* Free-running per-interface counters a network driver reports. All wrap at
 * 2^32 and are never reset, so a consumer takes differences between two reads
 * rather than treating a value as a total. `drops` are frames the driver itself
 * discarded (no buffer, no subscriber); `errors` are failures the device
 * reported. */
typedef struct {
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_drops;
    uint32_t tx_drops;
    uint32_t rx_errors;
    uint32_t tx_errors;
} netdrv_stats_t;

/* What a network stack hands a NIC driver to attach to its frame transport
 * (NETDRV_IPC_ATTACH_REQ; docs/architecture/22, "Driver Frame Transport").
 * The STACK is the client of the attachment: it owns this descriptor's buffer
 * and both rings and lends all three READ|WRITE to the driver, which maps the
 * rings for the attachment's life and writes only the fields marked out.
 *
 * Each ring is a wasmos/ringbuf.h region (*_bytes = header + capacity) the
 * stack initialised; each record is one whole Ethernet frame without FCS. The
 * rx ring carries frames from the wire to the stack (the driver produces), the
 * tx ring from the stack to the wire (the driver consumes). Each party owns one
 * doorbell, a notification endpoint it grants the other (docs/architecture/09,
 * "Notify Grants: Peer Doorbells"), and rings the other's when a publish finds
 * the consumer read to the end (wasmos_ringbuf_publish_wake) and when it frees
 * room the producer armed a wait for (wasmos_ringbuf_space_waiter). */
typedef struct __attribute__((packed)) {
    uint16_t version;         /* in: NETDRV_ATTACH_DESCRIPTOR_VERSION */
    uint16_t bytes;           /* in: sizeof(netdrv_attach_descriptor_v1_t) */
    uint32_t rx_buffer_id;    /* in: wire -> stack ring */
    uint32_t rx_bytes;        /* in: its region size */
    uint32_t tx_buffer_id;    /* in: stack -> wire ring */
    uint32_t tx_bytes;        /* in: its region size */
    uint32_t stack_doorbell;  /* in: the stack's notification endpoint */
    uint32_t driver_doorbell; /* out: the driver's notification endpoint */
    uint32_t link_up;         /* out: 1 when the carrier is up */
    uint32_t status_word;     /* out: the device's status word */
    uint32_t mtu;             /* out: largest IP packet a frame carries */
    uint8_t mac[6];           /* out: the interface's hardware address */
    uint16_t reserved;        /* 0 */
} netdrv_attach_descriptor_v1_t;

/* Direction a DMA mapping permits, named from the DEVICE's point of view:
 * TO_DEVICE means the device reads driver memory, FROM_DEVICE means it writes
 * into it. A mapping must be requested for the direction it is actually used in,
 * so a buffer the device fills needs FROM_DEVICE even though the driver reads
 * it. BIDIR is both bits, not a third value. */
enum {
    WASMOS_DMA_DIR_TO_DEVICE = 1 << 0,
    WASMOS_DMA_DIR_FROM_DEVICE = 1 << 1,
    WASMOS_DMA_DIR_BIDIR = WASMOS_DMA_DIR_TO_DEVICE | WASMOS_DMA_DIR_FROM_DEVICE
};

/* DMA statuses are the packed dma domain in abi/errors.yaml:
 * WASMOS_ERR_NONE (0) on success, else a negative WASMOS_ERR_DMA_*. */

/* Which way to synchronise a DMA mapping's contents. Note these are ordinal
 * values 1/2/3, NOT the bit flags of WASMOS_DMA_DIR_* above, despite the
 * parallel names -- BIDIR here happens to equal the OR of the other two, but the
 * two enumerations are not interchangeable. Sync TO_DEVICE after the driver
 * writes a buffer the device will read; sync FROM_DEVICE before the driver reads
 * one the device has written. */
enum { WASMOS_DMA_SYNC_TO_DEVICE = 1, WASMOS_DMA_SYNC_FROM_DEVICE = 2, WASMOS_DMA_SYNC_BIDIR = 3 };

/* Cache policy for wasmos_region_alloc (driver-owned pinned DMA regions). */
enum {
    WASMOS_REGION_CACHE_WB = 0, /* write-back: coherent, virtqueue rings on x86 */
    WASMOS_REGION_CACHE_WC = 1  /* write-combining: reserved, refused with DMA_INVALID */
};

/* Trigger/polarity flags for wasmos_irq_configure. Default (no flags) is
 * edge-triggered active-high (ISA). PCI INTx lines are level + active-low. */
enum { WASMOS_IRQ_TRIGGER_LEVEL = 1 << 0, WASMOS_IRQ_POLARITY_LOW = 1 << 1 };

/* --- Module metadata descriptor --------------------------------------------
 *
 * What process-manager reports about one packaged driver: how it matches, what
 * capabilities it asked for, and which register windows it declared. A
 * descriptor because the region list is variable-length by nature and the four
 * argument words of the packed form are already full -- there are spare bits in
 * them, but a region declaration is not a bit field and pretending otherwise is
 * how the device-publish encoding ended up smuggling an I/O base through an
 * unused argument half.
 *
 * The consumer supplies the buffer and lends it WRITE; PM fills it and replies
 * with the byte count. Versioned and length-checked, so it grows by appending. */
#define WASMOS_MODULE_META_DESC_VERSION 3u

/* Region kinds. Mirrors the app-format enum in src/kernel/include/wasmos_app.h;
 * a service cannot include kernel headers, so the two must move together. */
enum { WASMOS_APP_REGION_IO = 0, WASMOS_APP_REGION_BAR = 1 };

/* One declared register window: a fixed I/O range, or a BAR of the matched
 * device resolved by whoever holds the device record. A BAR resolves to an
 * I/O-port or a memory-mapped grant according to the BAR's own kind. */
typedef struct __attribute__((packed)) {
    uint8_t kind;
    uint8_t bar_index;
    uint16_t first;
    uint16_t last;
} wasmos_region_desc_t;

/* Region declarations one module descriptor can carry. Matches
 * WASMOS_REGION_LIMIT for the same reason: a driver needing more disjoint
 * windows than this is describing a device the model does not fit. */
#define WASMOS_MODULE_META_MAX_REGIONS 4u

/* PM's report on what a packaged driver declares ABOUT ITSELF: the capabilities
 * it requests, the register windows it needs, and whether the early storage path
 * depends on it.
 *
 * It deliberately says nothing about which DEVICE the driver binds to. That
 * binding is a policy decision expressed in the device-manager rules
 * (scripts/system/devmgr/rules/), not a property a package may assert about the
 * hardware it will be given; a driver that could name its own device would bind
 * ahead of the rules and there would be two answers to the same question.
 *
 * `region_count` is how many of `regions` are populated; the descriptor is
 * zero-filled before use, so entries past it read as zero rather than being
 * meaningful. */
typedef struct __attribute__((packed)) {
    uint32_t version; /* = WASMOS_MODULE_META_DESC_VERSION */
    uint8_t storage_bootstrap;
    uint8_t reserved0[3];
    uint32_t cap_flags;
    uint32_t region_count;
    wasmos_region_desc_t regions[WASMOS_MODULE_META_MAX_REGIONS];
    /* The DMA pinning budget the package declares, in pages (the flags of its
     * first dma.buffer capability record, the one the kernel grants); 0 when it
     * requests no DMA. A spawn profile that
     * grants DMA carries this as its max_bytes, so the driver keeps the budget
     * its manifest asked for. */
    uint32_t dma_budget_pages;
} wasmos_module_meta_desc_t;

/* Request and reply record of PROC_IPC_MODULE_META_FILE, at the start of the
 * region the caller names in a transfer buffer it owns and lends the process
 * manager READ|WRITE. The caller fills the request fields; the path is a byte
 * string (not NUL-terminated) in the same region at path_off from the
 * descriptor, 1..SPAWN_WATCH_PATH_MAX bytes. On success the process manager
 * fills `meta` from the package at that path; on failure it is untouched. */
typedef struct __attribute__((packed)) {
    /* request */
    uint32_t version; /* = MODULE_META_FILE_DESC_VERSION */
    uint32_t path_off;
    uint32_t path_len;
    uint32_t reserved0;
    /* reply */
    wasmos_module_meta_desc_t meta;
} wasmos_module_meta_file_desc_t;

/* Request and reply record of PROC_IPC_APP_ASSET, at the start of the region
 * the caller names in a transfer buffer it owns and lends the process manager
 * READ|WRITE. The caller fills the request fields: the process, and the asset's
 * name as 1..63 bytes (not NUL-terminated) at name_off, and the data area of
 * data_cap bytes at data_off, both from the start of the region and inside it.
 * On success the process manager copies the asset's bytes to the data area and
 * fills `format` (WASMOS_APP_ASSET_FORMAT_*) and `size`; for an asset larger
 * than data_cap it fills `size` alone, so the caller can ask again with room. */
#define WASMOS_APP_ASSET_DESC_VERSION 1u
typedef struct __attribute__((packed)) {
    /* request */
    uint32_t version; /* = WASMOS_APP_ASSET_DESC_VERSION */
    uint32_t pid;
    uint32_t name_off;
    uint32_t name_len;
    uint32_t data_off;
    uint32_t data_cap;
    /* reply */
    uint32_t format;
    uint32_t size;
} wasmos_app_asset_desc_t;

/* Request and reply record of PROC_IPC_APP_VERIFY, at the start of the region
 * the caller names in a transfer buffer it owns and lends the process manager
 * READ|WRITE. The caller fills the request fields; the path is a byte string
 * (not NUL-terminated) in the same region at path_off from the descriptor,
 * 1..SPAWN_WATCH_PATH_MAX bytes, absolute (the process manager reads it with
 * its own working directory, the root). On success the process manager fills
 * the reply fields from the package at that path; on failure they are
 * untouched. */
typedef struct __attribute__((packed)) {
    /* request */
    uint32_t version; /* = APP_VERIFY_DESC_VERSION */
    uint32_t path_off;
    uint32_t path_len;
    uint32_t reserved0;
    /* reply */
    uint32_t trust; /* APP_TRUST_* */
    uint32_t size;  /* the package's size in bytes */
    /* The key id the signature record names (first 16 bytes of BLAKE2b-256
     * over the key's DER SubjectPublicKeyInfo, docs/architecture/13); zero for
     * an unsigned package. For APP_TRUST_INVALID and _ALLOWED it names a key
     * that did not verify the package, which may be one no trusted key is. */
    uint8_t key_id[16];
} wasmos_app_verify_desc_t;

/* Request and reply record of PROC_IPC_SIGNED_FILE_READ, at the start of the
 * region the caller names in a transfer buffer it owns and lends the process
 * manager READ|WRITE. The caller fills the request fields; the path is a byte
 * string (not NUL-terminated) in the same region at path_off from the
 * descriptor, 1..SPAWN_WATCH_PATH_MAX bytes, absolute; the data area is
 * data_cap bytes at data_off from the descriptor, also inside the region and
 * apart from the descriptor. On success the process manager copies the
 * payload it verified (wasmos_signed_file_format.h) into the data area and
 * fills the reply fields; for a payload larger than data_cap it fills
 * payload_size alone (SIGNED_FILE_TOO_LARGE), so the caller can ask again
 * with room; on any other failure they are untouched. */
typedef struct __attribute__((packed)) {
    /* request */
    uint32_t version; /* = SIGNED_FILE_DESC_VERSION */
    uint32_t path_off;
    uint32_t path_len;
    uint32_t kind; /* WASMOS_SIGNED_FILE_KIND_* the file must be */
    uint32_t data_off;
    uint32_t data_cap;
    /* reply */
    /* APP_TRUST_SYSTEM, _PUBLISHER, _UNSIGNED or _INVALID, decided by the keys
     * packages are checked with; the allowlist does not apply. */
    uint32_t trust;
    uint32_t payload_size;
    /* The key id the signature record names, zero for an unsigned file. */
    uint8_t key_id[16];
} wasmos_signed_file_desc_t;

/* One [deps] record of a spawned package as PROC_IPC_SPAWN_WATCHED reports it:
 * strength and kind are WASMOS_APP_DEP_* (src/kernel/include/wasmos_app.h,
 * docs/architecture/13-runtime-and-packaging.md); name is NUL-terminated
 * within its field. */
typedef struct {
    uint8_t strength;
    uint8_t kind;
    uint8_t name_len;
    uint8_t reserved0;
    char name[SPAWN_WATCH_DEP_NAME_MAX];
} wasmos_spawn_watch_dep_t;

/* Request and reply record of PROC_IPC_SPAWN_WATCHED, at the start of the
 * region the caller names in a transfer buffer it owns and lends READ|WRITE.
 * The caller fills the request fields; the PM fills the reply fields on
 * success, with an empty cause chain, and only the cause chain on failure.
 *
 * error_flags/error_chain are the {flags, chain} block of the error object
 * (wasmos_error_t without its transport, which the receive supplies; doc 34,
 * Result representation). On PROC_IPC_ERROR, chain[0] is arg1's code and the
 * frames after it are what caused it -- proc_spawn.SPAWN_FAILED over the
 * process-domain step the kernel's process creation failed at. A descriptor of
 * another version, or in a region not lent to the PM READ|WRITE, keeps the
 * block as the caller wrote it, so a caller zeroes
 * it and reads an empty chain as "arg1 is all there is". path and args are byte strings in the same
 * region at the given offsets from the descriptor, not NUL-terminated; args_len 0 means no
 * arguments.
 *
 * notify_endpoint must be an endpoint the caller owns. CHILD_READY and
 * CHILD_EXITED for this child go there, and nowhere else.
 *
 * tty pins a wants_tty child to a text slot, encoded as slot + 1; 0 lets the PM
 * pick, as PROC_SPAWN_PATH_TTY does.
 *
 * caps_len 0 spawns without hardware access. Otherwise caps_off names a
 * wasmos_spawn_caps_v2_t and its tail arrays in the same region, caps_len bytes
 * exactly, which the child holds from its first instruction; a descriptor that
 * does not parse is WASMOS_ERR_PROC_SPAWN_BAD_CAPS and no child.
 *
 * flags is SPAWN_WATCH_FLAG_*. With SPAWN_WATCH_FLAG_MODULE the path is a boot
 * module's app name, and args_len and tty must be 0. With
 * SPAWN_WATCH_FLAG_CAP_LIMIT, cap_limit is a mask of capability kinds
 * (1 << WASMOS_CAP_*) the child's manifest may name; a package naming any
 * other (ipc.basic aside) is refused CAP_NOT_GRANTABLE. Without it cap_limit
 * must be 0. */
typedef struct {
    /* request */
    uint32_t version; /* = SPAWN_WATCH_DESC_VERSION */
    uint32_t notify_endpoint;
    uint32_t tty;
    uint32_t path_off;
    uint32_t path_len;
    uint32_t args_off;
    uint32_t args_len;
    uint32_t caps_off;
    uint32_t caps_len;
    uint32_t flags;
    uint32_t cap_limit;
    /* reply */
    uint32_t pid;
    uint32_t app_flags;
    uint32_t dep_count;
    wasmos_spawn_watch_dep_t deps[SPAWN_WATCH_DEPS_MAX];
    /* cause chain */
    uint32_t error_flags; /* WASMOS_ERR_FLAG_* */
    wasmos_frame_t error_chain[WASMOS_ERR_CHAIN_DEPTH];
} wasmos_spawn_watch_desc_t;
_Static_assert(sizeof(wasmos_spawn_watch_dep_t) == 4u + SPAWN_WATCH_DEP_NAME_MAX,
               "wasmos_spawn_watch_dep_t is part of the PROC_IPC_SPAWN_WATCHED ABI");
_Static_assert(sizeof(wasmos_spawn_watch_desc_t) ==
                   56u + SPAWN_WATCH_DEPS_MAX * sizeof(wasmos_spawn_watch_dep_t) + 36u,
               "wasmos_spawn_watch_desc_t is part of the PROC_IPC_SPAWN_WATCHED ABI");

/* FSMGR_IPC_MOUNT_WAIT_REQ request record (abi/opcodes.yaml), in a transfer
 * buffer the caller owns and lends READ to fs-manager. `path` is the absolute
 * mount path, NUL-terminated; path_len counts its bytes without the NUL. */
typedef struct {
    uint32_t version; /* FSMGR_MOUNT_WAIT_DESC_VERSION */
    uint32_t path_len;
    char path[FSMGR_MOUNT_WAIT_PATH_MAX + 1];
} wasmos_fsmgr_mount_wait_desc_t;
_Static_assert(sizeof(wasmos_fsmgr_mount_wait_desc_t) == 8u + FSMGR_MOUNT_WAIT_PATH_MAX + 1u,
               "wasmos_fsmgr_mount_wait_desc_t is part of the FSMGR_IPC_MOUNT_WAIT_REQ ABI");

/* FSMGR_IPC_LIST_OPEN_REQ request record (abi/opcodes.yaml), at the start of a
 * transfer buffer the caller owns and lends READ|WRITE to fs-manager. It names
 * whose open files to list -- the client context `context_id`, or every client
 * when `all` is non-zero -- and the position to continue from (0 for the
 * first request, then the RESP's arg3). fs-manager overwrites the buffer with
 * fsmgr_open_file_t records. */
#define FSMGR_LIST_OPEN_DESC_VERSION 1u
typedef struct {
    uint32_t version; /* FSMGR_LIST_OPEN_DESC_VERSION */
    uint32_t context_id;
    uint32_t all;
    uint32_t cursor;
} wasmos_fsmgr_list_open_desc_t;
_Static_assert(sizeof(wasmos_fsmgr_list_open_desc_t) == 16u,
               "wasmos_fsmgr_list_open_desc_t is part of the FSMGR_IPC_LIST_OPEN_REQ ABI");

/* FS_IPC_READDIR_REQ's backend leg (abi/opcodes.yaml): the record at the
 * start of a transfer buffer fs-manager owns and lends the backend READ, with
 * the mount-relative path of the directory to list right after it (path_len
 * bytes, no NUL). The listing goes into the CLIENT's buffer `out_buffer_id`,
 * which fs-manager reborrows to the backend WRITE, from offset 0 and at most
 * `out_cap` bytes: one line per entry, its name, a '/' for a directory, and a
 * '\n', whole lines only. `cursor` is how many entries to skip -- 0 for the
 * first request, then the previous reply's arg3. */
#define FS_READDIR_DESC_VERSION 1u
typedef struct {
    uint32_t version; /* FS_READDIR_DESC_VERSION */
    uint32_t path_len;
    int32_t out_buffer_id;
    uint32_t out_cap;
    uint32_t cursor;
    uint32_t reserved; /* 0 */
} wasmos_fs_readdir_desc_t;
_Static_assert(sizeof(wasmos_fs_readdir_desc_t) == 24u,
               "wasmos_fs_readdir_desc_t is part of the FS_IPC_READDIR_REQ ABI");

/* Completion-channel fs requests (docs/architecture/33-completion-ports.md,
 * "Request payloads"): the SQ payload of every FS_IPC_* request on a channel,
 * from a client to fs-manager and from fs-manager to a backend, one encoding
 * for both hops. Little-endian, 4-byte aligned; each record is followed by the
 * bytes it names. The completion carries the IPC response's words in reply[]
 * and the bytes placed in the result target in result_length (the FS_IPC_*
 * docs in abi/opcodes.yaml). */

/* OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK, CHDIR, READLINK,
 * READ_PATH. Followed by path_len bytes of path; RENAME and SYMLINK add a NUL
 * and second_len bytes (the destination, or the link's target). */
typedef struct {
    uint32_t path_len;       /* 0 < path_len < FSMGR_PATH_MAX; CHDIR: 0 = the root */
    uint32_t flags;          /* OPEN: O_*; STAT: FS_PATH_NOFOLLOW; else 0 */
    uint32_t second_len;     /* RENAME, SYMLINK; else 0 */
    uint32_t opener_context; /* client hop: 0. Backend hop, OPEN: the client's
                              * context, 0 for fs-manager's own opens */
} wasmos_fs_path_req_t;
_Static_assert(sizeof(wasmos_fs_path_req_t) == 16u,
               "wasmos_fs_path_req_t is part of the fs channel ABI");

/* READ, SEEK, CLOSE. A READ names no count: the request's result_max is the
 * count. */
typedef struct {
    uint32_t fd;       /* client hop: the client's fd; backend hop: the backend's */
    uint32_t arg1;     /* SEEK: FS_IPC_SEEK_REQ's arg1; else 0 */
    uint32_t arg2;     /* SEEK: FS_IPC_SEEK_REQ's arg2; else 0 */
    uint32_t reserved; /* 0 */
} wasmos_fs_fd_req_t;
_Static_assert(sizeof(wasmos_fs_fd_req_t) == 16u,
               "wasmos_fs_fd_req_t is part of the fs channel ABI");

/* WRITE. Followed by `length` bytes when data_buffer_id is 0; inline while
 * 16 + length <= the channel's max_request. */
typedef struct {
    uint32_t fd;
    uint32_t length;         /* bytes to write */
    uint32_t data_buffer_id; /* 0: the bytes follow; else a buffer lent READ to
                              * the receiver by its client (fs-manager's
                              * reborrow on the backend hop) */
    uint32_t data_offset;    /* where the bytes start in it */
} wasmos_fs_write_req_t;
_Static_assert(sizeof(wasmos_fs_write_req_t) == 16u,
               "wasmos_fs_write_req_t is part of the fs channel ABI");

/* READDIR. Client hop: path_len 0, the working directory is listed. Backend
 * hop: followed by the mount-relative path. */
typedef struct {
    uint32_t cursor; /* 0 first, then the previous completion's reply[3] */
    uint32_t path_len;
} wasmos_fs_readdir_req_t;
_Static_assert(sizeof(wasmos_fs_readdir_req_t) == 8u,
               "wasmos_fs_readdir_req_t is part of the fs channel ABI");

/* SYSFS_REGISTER_REQ descriptor (abi/opcodes.yaml; docs/architecture/40-sysfs.md,
 * "Registration"), in a transfer buffer the OWNER owns and lends READ to sysfs:
 * this header, then `count` entries. Each entry is a wasmos_sysfs_entry_t
 * followed by its name (name_len bytes) and, for a LINK, its target
 * (target_len bytes), neither NUL-terminated; the next entry starts at the byte
 * after them, with no padding, so a reader copies each header out rather than
 * addressing it in place.
 *
 * parent_token 0 makes `name` a path from /sys whose last component is the new
 * node and whose directory must exist; otherwise `name` is one component under
 * the node the same owner registered as parent_token. `token` is the owner's
 * own name for the node: non-zero and unique among the owner's nodes, chosen
 * by the owner and never assigned by sysfs. `kind` is a SYSFS_NODE_*, `flags`
 * SYSFS_ENTRY_* bits (0 in the first version), and target_len is 0 unless the
 * kind is SYSFS_NODE_LINK.
 *
 * The same entry layout answers SYSFS_LIST_REQ (several) and SYSFS_LOOKUP_REQ
 * (one), with parent_token naming the listed directory. */
#define WASMOS_SYSFS_REGISTER_VERSION 1u
typedef struct {
    uint32_t version; /* WASMOS_SYSFS_REGISTER_VERSION */
    uint32_t count;
} wasmos_sysfs_register_header_t;
_Static_assert(sizeof(wasmos_sysfs_register_header_t) == 8u,
               "wasmos_sysfs_register_header_t is part of the SYSFS_REGISTER_REQ ABI");

typedef struct {
    uint64_t parent_token;
    uint64_t token;
    uint8_t kind;  /* SYSFS_NODE_* */
    uint8_t flags; /* SYSFS_ENTRY_*; 0 */
    uint16_t name_len;
    uint16_t target_len;
    uint16_t reserved; /* 0 */
} wasmos_sysfs_entry_t;
_Static_assert(sizeof(wasmos_sysfs_entry_t) == 24u,
               "wasmos_sysfs_entry_t is part of the SYSFS_REGISTER_REQ ABI");

/* SYSFS_RENDER_REQ, SYSFS_LIST_REQ and SYSFS_LOOKUP_REQ request record, at the
 * start of a buffer SYSFS owns and lends READ|WRITE to the owner: sysfs is the
 * client of those exchanges. The owner writes its answer into
 * [out_offset, out_offset + out_cap) and nowhere else. LIST reads `cursor`, the
 * index of the first child to name; LOOKUP's name follows this record
 * (name_len bytes). */
#define WASMOS_SYSFS_REQUEST_VERSION 1u
typedef struct {
    uint32_t version; /* WASMOS_SYSFS_REQUEST_VERSION */
    uint32_t cursor;
    uint64_t token;
    uint32_t out_offset;
    uint32_t out_cap;
    uint16_t name_len;
    uint16_t reserved0; /* 0 */
    uint32_t reserved1; /* 0 */
} wasmos_sysfs_request_t;
_Static_assert(sizeof(wasmos_sysfs_request_t) == 32u,
               "wasmos_sysfs_request_t is part of the SYSFS_RENDER_REQ ABI");

/* SYSFS_STREAM_OPEN_REQ, _READ_REQ, _WRITE_REQ and _CLOSE_REQ request record,
 * at the start of a buffer SYSFS owns and lends READ to the owner of a STREAM
 * node (docs/architecture/40-sysfs.md, "Owner Streams"). `stream` is sysfs's
 * id for the open descriptor, unique among its open descriptors while that one
 * is open; every request of one descriptor carries the same id. OPEN reads
 * `opener_context` (the context that opened the file, as fs-manager names it)
 * and `flags` (its O_* open flags). READ and WRITE read `data_buffer`, the
 * reader's buffer, `data_borrow`, sysfs's reborrow of it to the owner for this
 * one request (WRITE for a READ, READ for a WRITE), and `len`, the most bytes
 * to move; the bytes are at offset 0 of the reader's buffer. */
#define WASMOS_SYSFS_STREAM_REQUEST_VERSION 1u
typedef struct {
    uint32_t version; /* WASMOS_SYSFS_STREAM_REQUEST_VERSION */
    uint32_t stream;
    uint64_t token;
    uint32_t opener_context;
    uint32_t flags;
    int32_t data_buffer;
    int32_t data_borrow;
    uint32_t len;
    uint32_t reserved; /* 0 */
} wasmos_sysfs_stream_request_t;
_Static_assert(sizeof(wasmos_sysfs_stream_request_t) == 40u,
               "wasmos_sysfs_stream_request_t is part of the SYSFS_STREAM_*_REQ ABI");

/* One open file in an FSMGR_IPC_LIST_OPEN_REQ listing: the client context that
 * holds it, the fd that client knows it by, and the length of the absolute path
 * it was opened as, whose bytes follow the record (not NUL-terminated). The
 * next record starts at the next 4-byte boundary. A path longer than
 * fs-manager keeps is cut short; path_len 0 means none was recorded. */
typedef struct {
    uint32_t context_id;
    int32_t fd;
    uint32_t path_len;
} fsmgr_open_file_t;
_Static_assert(sizeof(fsmgr_open_file_t) == 12u,
               "fsmgr_open_file_t is part of the FSMGR_IPC_LIST_OPEN_REQ ABI");

/* SUPERVISOR_IPC_SUBMIT_REQ request record (abi/opcodes.yaml), in a transfer
 * buffer the submitter owns and lends READ to the supervisor. `spec` is one
 * NUL-terminated unit line whose grammar the opcode documents; spec_len counts
 * its bytes without the NUL.
 *
 * caps_len 0 means the unit runs without hardware access. Otherwise `caps`
 * holds caps_len bytes of wasmos_spawn_caps_v2_t and its region grants, which every
 * spawn of the unit carries (wasmos_spawn_watch_desc_t). A request for DMA is
 * refused with WASMOS_ERR_SUPERVISOR_DMA_CAPS. */
typedef struct {
    uint32_t version; /* SUPERVISOR_SUBMIT_DESC_VERSION */
    uint32_t spec_len;
    char spec[SUPERVISOR_SPEC_MAX + 1];
    uint32_t caps_len;
    uint32_t reserved0;
    uint8_t caps[SUPERVISOR_CAPS_MAX];
} wasmos_supervisor_submit_desc_t;
_Static_assert(sizeof(wasmos_supervisor_submit_desc_t) ==
                   8u + SUPERVISOR_SPEC_MAX + 1u + 8u + SUPERVISOR_CAPS_MAX,
               "wasmos_supervisor_submit_desc_t is part of the SUPERVISOR_IPC_SUBMIT_REQ ABI");

/* DISPLAY_IPC_FLUSH_REQ (abi/opcodes.yaml): the rectangles to present, in
 * framebuffer pixels, in a transfer buffer the caller owns and lends READ to the
 * display. A descriptor carries at most DISPLAY_FLUSH_RECTS_MAX rects, and its
 * size on the wire covers the header and `count` rects, no more:
 * DISPLAY_FLUSH_DESC_SIZE(count). A rect with zero width or height presents
 * nothing; a rect that crosses the scanout's edge is clipped to it. */
#define DISPLAY_FLUSH_DESC_VERSION 1u
#define DISPLAY_FLUSH_RECTS_MAX 16u

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} wasmos_display_rect_t;

typedef struct {
    uint32_t version; /* DISPLAY_FLUSH_DESC_VERSION */
    uint32_t count;   /* rects that follow, <= DISPLAY_FLUSH_RECTS_MAX */
    wasmos_display_rect_t rects[DISPLAY_FLUSH_RECTS_MAX];
} wasmos_display_flush_desc_t;
_Static_assert(sizeof(wasmos_display_rect_t) == 16u,
               "wasmos_display_rect_t is part of the DISPLAY_IPC_FLUSH_REQ ABI");
_Static_assert(sizeof(wasmos_display_flush_desc_t) == 8u + 16u * DISPLAY_FLUSH_RECTS_MAX,
               "wasmos_display_flush_desc_t is part of the DISPLAY_IPC_FLUSH_REQ ABI");

#define DISPLAY_FLUSH_DESC_SIZE(count) (8u + 16u * (uint32_t)(count))

/* DISPLAY_IPC_SET_MODE_REQ (abi/opcodes.yaml): the geometry to scan out next, in
 * pixels, in a transfer buffer the caller owns and lends READ to the display.
 * The pixel format is the scanout's own (B8G8R8X8, the little-endian 0x00RRGGBB
 * every writer stores); stride is in pixels and is at least width. */
#define DISPLAY_MODE_DESC_VERSION 1u

typedef struct {
    uint32_t version; /* DISPLAY_MODE_DESC_VERSION */
    uint32_t width;
    uint32_t height;
    uint32_t stride;
} wasmos_display_mode_desc_t;
_Static_assert(sizeof(wasmos_display_mode_desc_t) == 16u,
               "wasmos_display_mode_desc_t is part of the DISPLAY_IPC_SET_MODE_REQ ABI");

/* Names one unit in a request about it (SUPERVISOR_IPC_KILL_REQ,
 * SUPERVISOR_IPC_RETRACT_REQ, SUPERVISOR_IPC_STOP_REQ, SUPERVISOR_IPC_START_REQ,
 * abi/opcodes.yaml), in a transfer buffer the caller owns and lends READ to the
 * supervisor. `name` is NUL-terminated; name_len counts its bytes without the
 * NUL. `flags` are SUPERVISOR_UNIT_FLAG_* (abi/constants.yaml), 0 for none. */
typedef struct {
    uint32_t version; /* SUPERVISOR_UNIT_DESC_VERSION */
    uint32_t name_len;
    char name[SUPERVISOR_UNIT_NAME_MAX + 1];
    uint32_t flags; /* SUPERVISOR_UNIT_FLAG_* (version 2) */
} wasmos_supervisor_unit_desc_t;
_Static_assert(sizeof(wasmos_supervisor_unit_desc_t) == 12u + SUPERVISOR_UNIT_NAME_MAX + 1u,
               "wasmos_supervisor_unit_desc_t is part of the SUPERVISOR_IPC_KILL_REQ ABI");

/* SUPERVISOR_IPC_LIST_REQ request record (abi/opcodes.yaml), in a transfer
 * buffer the caller owns and lends READ|WRITE to the supervisor, followed
 * directly by room for `capacity` wasmos_supervisor_unit_record_t. The caller
 * fills version and capacity; the supervisor fills total and count. */
typedef struct {
    uint32_t version;  /* SUPERVISOR_LIST_DESC_VERSION */
    uint32_t capacity; /* records the region after this header holds */
    uint32_t total;    /* reply: units the supervisor holds */
    uint32_t count;    /* reply: records written, min(total, capacity) */
} wasmos_supervisor_list_desc_t;
_Static_assert(sizeof(wasmos_supervisor_list_desc_t) == 16u,
               "wasmos_supervisor_list_desc_t is part of the SUPERVISOR_IPC_LIST_REQ ABI");

/* One unit as SUPERVISOR_IPC_LIST_REQ reports it. */
typedef struct {
    char name[SUPERVISOR_UNIT_NAME_MAX + 1]; /* NUL-terminated */
    uint32_t state;                          /* SUPERVISOR_UNIT_STATE_* */
    uint32_t restart;                        /* SUPERVISOR_RESTART_* */
    uint32_t cls;                            /* SUPERVISOR_CLASS_* */
    uint32_t tty;                            /* pinned text slot + 1; 0 when unpinned */
    uint32_t pid;                            /* the running instance; 0 when none */
    uint32_t restart_count;                  /* restarts over the unit's lifetime */
    uint32_t last_reason;                    /* PROC_EXIT_REASON_* of the last end; 0 before one */
    int32_t last_status;                     /* exit status of the last end, or a spawn's error */
    uint32_t probe_interval_ms; /* liveness probe period of the running instance; 0 = not probed */
    uint32_t probes_answered;   /* liveness probes the running instance answered */
    uint32_t probe_misses;      /* liveness probes missed in a row */
    char parent[SUPERVISOR_UNIT_NAME_MAX +
                1]; /* the parent= unit, NUL-terminated; empty when none */
} wasmos_supervisor_unit_record_t;
_Static_assert(sizeof(wasmos_supervisor_unit_record_t) ==
                   2u * (SUPERVISOR_UNIT_NAME_MAX + 1u) + 44u,
               "wasmos_supervisor_unit_record_t is part of the SUPERVISOR_IPC_LIST_REQ ABI");

/* --- PCI device descriptor -------------------------------------------------
 *
 * What pci-bus publishes about one enumerated function. A descriptor in a
 * transfer buffer rather than packed IPC arguments, because the interesting
 * facts about a PCI function do not fit in four words and keep growing: six
 * BARs, capability offsets, class triplet, interrupt routing. The packed form
 * had already been reduced to smuggling a second I/O base through the unused
 * half of an argument.
 *
 * Extensible the same way svc_register_desc_t is: bump the version, append
 * fields, and let the reader check the byte length it was given. */
/* Six BARs is the PCI conventional-header limit, not a local choice. A 64-bit
 * BAR occupies two adjacent slots, so a function may expose fewer than six
 * usable windows. */
#define WASMOS_PCI_DEVICE_DESC_VERSION 1u
/* irq_line of a function whose interrupt pin is wired to nothing the platform
 * knows: PCI's "unknown or no connection" (PCI Local Bus 3.0, 6.2.4). Any other
 * value is the interrupt identifier the pin raises -- an ISA line on x86_64, a
 * GIC SPI INTID on aarch64 -- and is what the irq=XX startup argument carries. */
#define WASMOS_PCI_IRQ_NOT_ROUTED 0xFFu
#define WASMOS_PCI_BAR_COUNT 6u

enum {
    WASMOS_PCI_BAR_NONE = 0,  /* unimplemented: reads as zero */
    WASMOS_PCI_BAR_IO = 1,    /* I/O port window */
    WASMOS_PCI_BAR_MEM32 = 2, /* 32-bit memory window */
    WASMOS_PCI_BAR_MEM64 = 3  /* 64-bit memory window; consumes the next slot too */
};

/* One decoded BAR. `size` is 0 when unknown -- see the note in pci_bus.c on why
 * the size probe is not run during enumeration. */
typedef struct __attribute__((packed)) {
    uint8_t kind; /* WASMOS_PCI_BAR_* */
    uint8_t prefetchable;
    uint16_t reserved0;
    uint32_t reserved1;
    uint64_t base;
    uint64_t size;
} wasmos_pci_bar_t;

typedef struct __attribute__((packed)) {
    uint32_t version; /* = WASMOS_PCI_DEVICE_DESC_VERSION */
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t irq_line; /* config 0x3C; WASMOS_PCI_IRQ_NOT_ROUTED = not routed */
    uint8_t irq_pin;  /* config 0x3D; 0 = does not assert INTx */
    uint16_t vendor_id;
    uint16_t device_id;
    /* Config-space offsets of the interrupt capabilities, 0 when absent. Only
     * pci-bus can walk the capability list, so it reports what it found rather
     * than making every consumer ask. */
    uint16_t msi_cap_offset;
    uint16_t msix_cap_offset;
    wasmos_pci_bar_t bars[WASMOS_PCI_BAR_COUNT];
} wasmos_pci_device_desc_t;

/* Whole sectors one transfer to or from a transfer buffer (BLOCK_DST_XFER_BUFFER)
 * may carry: 64 KiB. A bound is needed because the request names a single
 * contiguous run; the server is free to transfer fewer and reports the count it
 * managed in the reply's arg1 (BLOCK_IPC_READ_RESP / BLOCK_IPC_WRITE_RESP), so a
 * server with a smaller limit -- a device's maximum segment size, or a staging
 * buffer of its own -- stays correct without the client knowing.
 *
 * A transfer buffer is one physically contiguous allocation, so the run is one
 * DMA range: one virtqueue data descriptor, at most two ATA PRD entries (one
 * may not cross a 64 KiB boundary). Mirrored as BLOCK_ZC_MAX_SECTORS in
 * src/libc/zig/driver.zig. */
#define WASMOS_BLOCK_ZC_MAX_SECTORS 128u

/* One block transfer, as its requester describes it. Carried in a transfer
 * buffer by BLOCK_IPC_READ_REQ and BLOCK_IPC_WRITE_REQ; see abi/opcodes.yaml for
 * the argument encoding that names it.
 *
 * A struct rather than packed message arguments because four words could not
 * hold what a transfer actually is. The packed form forced a 32-bit LBA (a 2 TiB
 * ceiling on a disk the descriptor can describe past), packed a borrow handle
 * above a sector count in one word, left no room to name the target device --
 * so backends inferred it from the sender's endpoint -- and needed a SECOND read
 * opcode for a transfer-buffer destination. All four of those are fields here.
 *
 * The request says WHERE data goes; it never carries the data. Payload still
 * lands directly in the named destination, which is what keeps a transfer
 * zero-copy, and routing it through this struct would undo that.
 *
 * A requester acquires and borrows ONE buffer per operation and writes a fresh
 * request into its own slot for each transfer; nothing here is acquired per
 * request. Concurrent requests need distinct slots, because a slot may not be
 * reused until its reply lands. */
typedef struct __attribute__((packed)) {
    uint32_t version; /* BLOCK_REQUEST_VERSION */
    /* The device's `block` class instance, i.e. which of the backend's devices
     * this transfer addresses. 0 means "the only device you serve", which a
     * single-disk backend may take as read. */
    uint32_t target;
    uint64_t lba;
    uint32_t sector_count;
    /* BLOCK_DST_XFER_BUFFER, the only kind. The retired kind 0 named a block
     * buffer by physical address and is refused with
     * WASMOS_ERR_BLOCK_DEV_DESTINATION_KIND (abi/constants.yaml). */
    uint32_t dst_kind;
    /* Zero. The word the retired kind 0 carried its physical address in; no
     * backend reads it. */
    uint32_t reserved;
    /* The OBJECT id, which xfer_buffer read/write take. The backend acts on it
     * only when xfer_buffer_lent_borrow says the request's sender lent it,
     * WRITE for a read and READ for a write. */
    int32_t dst_buffer_id;
    /* The sender's record of its grant. A backend never maps it: it maps the
     * borrow xfer_buffer_lent_borrow answers, so a client cannot name another
     * client's grant. */
    int32_t dst_borrow_id;
    /* Byte offset within the destination. The range
     * [dst_offset, dst_offset + sector_count * sector_bytes) must lie inside it. */
    uint32_t dst_offset;
} wasmos_block_request_t;

/* Audio (docs/architecture/39-audio.md). The audio service is a client of a pcm
 * driver, and an app a client of the audio service; each request descriptor and
 * each stream ring lives in a transfer buffer that hop's CLIENT owns. */

/* The class names: the service registers "audio", every sound driver "pcm". */
#define WASMOS_AUDIO_CLASS "audio"
#define WASMOS_PCM_CLASS "pcm"
#define WASMOS_MIDI_CLASS "midi"

/* File chooser (docs/architecture/20-graphics-framebuffer-and-compositor.md,
 * "File Chooser"). The service registers the name "filechooser". A request is
 * a wasmos_filechooser_request_t followed by its strings, all in one region of
 * a transfer buffer the CLIENT owns and lends READ|WRITE; every offset counts
 * from the region's start. The answer, a path list -- absolute paths, each
 * NUL-terminated, back to back -- is written into the same region at
 * result_off, at most result_cap bytes. */
#define WASMOS_FILECHOOSER_NAME "filechooser"
#define WASMOS_FILECHOOSER_VERSION 1u
/* Choose a directory instead of a file. */
#define WASMOS_FILECHOOSER_FLAG_DIRECTORY 0x1u

typedef struct __attribute__((packed)) {
    uint16_t version;       /* WASMOS_FILECHOOSER_VERSION */
    uint16_t bytes;         /* sizeof(wasmos_filechooser_request_t) */
    uint32_t flags;         /* WASMOS_FILECHOOSER_FLAG_* */
    uint32_t parent_window; /* the requester's compositor window, 0 for none */
    uint32_t title_off;     /* the dialog's title, UTF-8, not NUL-terminated */
    uint32_t title_len;
    uint32_t filter_off; /* ';'-separated name suffixes (".ogg;.mp3"); empty: every file */
    uint32_t filter_len;
    uint32_t start_off; /* the directory to start in; empty: the last one shown */
    uint32_t start_len;
    uint32_t result_off; /* where the path list goes */
    uint32_t result_cap;
} wasmos_filechooser_request_t;

/* Workbench (docs/architecture/20-graphics-framebuffer-and-compositor.md,
 * "Workbench"). The desktop shell registers the name "workbench" and answers
 * WORKBENCH_IPC_LIST_REQ and WORKBENCH_IPC_LAUNCH_REQ. A request is a
 * wasmos_workbench_request_t in a region of a transfer buffer the CLIENT owns
 * and lends READ|WRITE; every offset counts from the region's start. */
#define WASMOS_WORKBENCH_NAME "workbench"
#define WASMOS_WORKBENCH_VERSION 2u

/* LAUNCH: name_off/name_len is the absolute path of a package rather than the
 * name of a menu entry. */
#define WASMOS_WORKBENCH_LAUNCH_PATH 0x1u

typedef struct __attribute__((packed)) {
    uint16_t version;    /* WASMOS_WORKBENCH_VERSION */
    uint16_t bytes;      /* sizeof(wasmos_workbench_request_t) */
    uint32_t name_off;   /* LAUNCH: the entry's name, or with WASMOS_WORKBENCH_LAUNCH_PATH */
    uint32_t name_len;   /*   the package's absolute path; UTF-8, not NUL-terminated. */
                         /*   LIST: 0 */
    uint32_t cursor;     /* LIST: the first entry to write, 0 to start */
    uint32_t result_off; /* LIST: where the lines go */
    uint32_t result_cap; /* LIST: how many bytes they may take */
    uint32_t flags;      /* LAUNCH: WASMOS_WORKBENCH_LAUNCH_*; LIST: 0 */
    uint32_t args_off;   /* LAUNCH by path: an argument list (each argument NUL- */
    uint32_t args_len;   /*   terminated, args_len bytes in all; 0 for none) */
} wasmos_workbench_request_t;

/* App registry (docs/architecture/23-cli-and-user-space.md, "App Registry").
 * The registry registers the name "appreg" under the class "apps" and answers
 * the APPREG_IPC_* requests (abi/opcodes.yaml). A LIST, an OPENERS or a
 * DESCRIBE (answered with one wasmos_appreg_entry_t) is a
 * wasmos_appreg_request_t in a region of a transfer buffer the CLIENT owns and
 * lends READ|WRITE; every offset counts from the region's start. */
#define WASMOS_APPREG_NAME "appreg"
#define WASMOS_APPREG_CLASS "apps"
#define WASMOS_APPREG_VERSION 2u

typedef struct __attribute__((packed)) {
    uint16_t version;    /* WASMOS_APPREG_VERSION */
    uint16_t bytes;      /* sizeof(wasmos_appreg_request_t) */
    uint32_t cursor;     /* the first entry to write, 0 to start */
    uint32_t result_off; /* where the records go */
    uint32_t result_cap; /* how many bytes they may take */
    uint32_t generation; /* written by the registry: the listing's generation */
    uint32_t flags;      /* 0; anything else is refused */
    uint32_t name_off;   /* OPENERS: the file's name, UTF-8, not NUL-terminated; */
    uint32_t name_len;   /*   LIST: 0 */
} wasmos_appreg_request_t;

/* wasmos_appreg_entry_t.flags. */
/* `name` is the package's file name: the launcher's own name is a verified
 * app's (trust SYSTEM or PUBLISHER), and a package no trusted key verified
 * never shows under it. */
#define WASMOS_APPREG_ENTRY_RENAMED 0x1u
/* The package could not be verified (it could not be read): `trust` is
 * APP_TRUST_INVALID and says nothing about its signature. */
#define WASMOS_APPREG_ENTRY_UNCHECKED 0x2u
/* The package carries the icon its manifest names, and the registry does not
 * serve it: the entry is RENAMED, or the icon is byte for byte a verified
 * app's. A client draws its generic icon, so an unverified package never shows
 * a verified app's. */
#define WASMOS_APPREG_ENTRY_ICON_WITHHELD 0x4u
/* The package's icon is larger than WASMOS_APPREG_ICON_MAX, and the registry
 * does not serve it: a client draws its generic icon. */
#define WASMOS_APPREG_ENTRY_ICON_TOO_LARGE 0x8u
/* The largest icon a LIST record carries, so a client that leaves room for
 * this much beside the strings can read every record. */
#define WASMOS_APPREG_ICON_MAX 32768u

/* One entry of a LIST: a launcher of one package. The four strings follow the
 * record in this order, UTF-8, not NUL-terminated, and then the icon's bytes;
 * `bytes` covers them and is padded to a multiple of 4, so the next record
 * starts `bytes` after this one. */
typedef struct __attribute__((packed)) {
    uint32_t bytes;
    uint8_t trust;         /* APP_TRUST_* of the package (PROC_IPC_APP_VERIFY) */
    uint8_t flags;         /* WASMOS_APPREG_ENTRY_* */
    uint16_t icon_format;  /* WASMOS_APP_ASSET_FORMAT_* of the icon; 0 for none */
    uint32_t cap_mask;     /* the capability kinds the package declares (1 << WASMOS_CAP_*) */
    uint8_t key_id[16];    /* the key its signature names; zero when unsigned */
    uint16_t name_len;     /* the launcher's name, else the app's display_name */
    uint16_t category_len; /* the launcher's category, else the app's, else "Other" */
    uint16_t path_len;     /* the package's absolute path */
    uint16_t args_len;     /* the launcher's arguments, each NUL-terminated; 0 for none */
    uint32_t icon_len;     /* the icon asset's bytes (the launcher's, else the app's); 0 for none */
} wasmos_appreg_entry_t;

/* wasmos_appreg_opener_t.role: how the app opens the file (the manifest's
 * `role`). */
#define WASMOS_APPREG_ROLE_EDITOR 0u
#define WASMOS_APPREG_ROLE_VIEWER 1u

/* One entry of an OPENERS: a package that opens the file. The two strings
 * follow the record in this order, UTF-8, not NUL-terminated; `bytes` covers
 * them and is padded to a multiple of 4. `name` follows the naming rule like
 * a LIST entry's, and `flags` says so. */
typedef struct __attribute__((packed)) {
    uint32_t bytes;
    uint8_t trust;     /* APP_TRUST_* of the package */
    uint8_t flags;     /* WASMOS_APPREG_ENTRY_RENAMED, _UNCHECKED */
    uint16_t role;     /* WASMOS_APPREG_ROLE_* */
    uint16_t name_len; /* the app's display_name */
    uint16_t path_len; /* the package's absolute path */
} wasmos_appreg_opener_t;

/* The install directory APPREG_IPC_INSTALL_REQ copies into and
 * APPREG_IPC_REMOVE_REQ removes from. */
#define WASMOS_APPREG_INSTALL_DIR "/user/apps"

/* The descriptor of an APPREG_IPC_INSTALL_REQ or APPREG_IPC_REMOVE_REQ, at
 * `arg1` of the client-owned buffer `arg0`, which the client lends READ; the
 * request's `arg2` covers it and the path. The path is UTF-8, not
 * NUL-terminated, at `path_off` from the descriptor: for INSTALL the package's
 * absolute path, for REMOVE a file name in WASMOS_APPREG_INSTALL_DIR ending
 * in ".wap". */
typedef struct __attribute__((packed)) {
    uint16_t version; /* WASMOS_APPREG_VERSION */
    uint16_t bytes;   /* sizeof(wasmos_appreg_package_t) */
    uint32_t path_off;
    uint32_t path_len;
    uint32_t flags; /* 0 */
} wasmos_appreg_package_t;

/* Sample formats a stream descriptor names. Little-endian, interleaved. */
#define WASMOS_AUDIO_FMT_U8 1u
#define WASMOS_AUDIO_FMT_S16LE 2u

#define WASMOS_AUDIO_DIR_PLAYBACK 1u

/* The one format a pcm driver plays: S16LE, stereo, 48 kHz (4 bytes a frame). */
#define WASMOS_PCM_RATE 48000u
#define WASMOS_PCM_CHANNELS 2u
#define WASMOS_PCM_FRAME_BYTES 4u

#define WASMOS_AUDIO_STREAM_OPEN_VERSION 1u
#define WASMOS_PCM_STREAM_OPEN_VERSION 1u

/* AUDIO_IPC_OPEN_REQ's descriptor (arg0 = buffer_id, arg1 = offset, arg2 = size,
 * the buffer lent READ to the service). The stream ring is a wasmos/ringbuf.h
 * ring in its own caller-owned buffer, lent READ|WRITE: the service maps it and
 * writes its `read` index. */
typedef struct __attribute__((packed)) {
    uint16_t version;        /* WASMOS_AUDIO_STREAM_OPEN_VERSION */
    uint16_t bytes;          /* sizeof(wasmos_audio_stream_open_t) */
    uint32_t direction;      /* WASMOS_AUDIO_DIR_PLAYBACK */
    uint32_t sample_format;  /* WASMOS_AUDIO_FMT_* */
    uint32_t channels;       /* 1 or 2 */
    uint32_t rate;           /* 8000..48000 Hz */
    uint32_t ring_buffer_id; /* the stream ring's buffer */
    uint32_t ring_borrow_id; /* the caller's grant of it to the service */
    uint32_t ring_bytes;     /* the ring region, header included */
} wasmos_audio_stream_open_t;

/* PCM_IPC_OPEN_REQ's descriptor, carried like the one above, from the audio
 * service to a pcm driver. Only the canonical format crosses this hop. */
typedef struct __attribute__((packed)) {
    uint16_t version;        /* WASMOS_PCM_STREAM_OPEN_VERSION */
    uint16_t bytes;          /* sizeof(wasmos_pcm_stream_open_t) */
    uint32_t rate;           /* WASMOS_PCM_RATE */
    uint32_t channels;       /* WASMOS_PCM_CHANNELS */
    uint32_t sample_format;  /* WASMOS_AUDIO_FMT_S16LE */
    uint32_t period_bytes;   /* requested; PCM_IPC_RESP arg2 names the one in force */
    uint32_t periods;        /* periods the driver keeps queued on the device */
    uint32_t ring_buffer_id; /* the device ring's buffer (the caller's) */
    uint32_t ring_borrow_id; /* the caller's grant of it to the driver */
    uint32_t ring_bytes;     /* the ring region, header included */
} wasmos_pcm_stream_open_t;

/* Pins the size for the Zig mirror in src/libc/zig/driver.zig, on the same terms
 * as wasmos_block_descriptor_t above: every field sits at its natural alignment
 * and the total is a multiple of 8, so the packed layout here and the
 * naturally-aligned mirror describe the same bytes. */
_Static_assert(sizeof(wasmos_block_request_t) == 40u,
               "wasmos_block_request_t layout changed; update BlockRequest in "
               "src/libc/zig/driver.zig to match");

/* One block device, as its backend describes it. Carried in a transfer buffer by
 * BLOCK_IPC_IDENTIFY_RESP and DEVMGR_PUBLISH_BLOCK_DEVICE; see abi/opcodes.yaml
 * for those two argument encodings.
 *
 * A struct rather than packed message arguments because the set of things a
 * caller must know about a disk is open-ended -- scheme, filesystem, GPT
 * identity, the LBA window -- and four argument words are not. Adding an
 * attribute here costs a field and a version bump; adding one to a packed
 * encoding costs a redefinition of what every existing bit means.
 *
 * `canonical_id` is the device's IDENTITY and every other field is an attribute
 * of it. The `block` service class instance is wasmos_block_fingerprint() of
 * that string, so a caller holding the id can address the device without a
 * lookup round trip, and a caller holding only the instance must ask.
 *
 * lba_start and lba_count are 64-bit because this is a byte payload rather than
 * a set of IPC arguments. The transfer opcodes still take a 32-bit LBA, so a
 * device may be DESCRIBED past the point BLOCK_IPC_READ_REQ can address it; see
 * the TODO on that opcode.
 *
 * A reader MUST reject a `version` it does not know instead of reading the
 * fields it recognizes: a later layout may redefine an existing field, and a
 * partial read is worse than a refusal. */
typedef struct __attribute__((packed)) {
    uint32_t version;   /* BLOCK_DESCRIPTOR_VERSION */
    uint32_t backend;   /* BLOCK_BACKEND_* */
    uint32_t unit;      /* backend-local device number */
    uint32_t partition; /* 0 = whole device, else partition-table slot */
    uint32_t scheme;    /* PARTITION_SCHEME_* */
    uint32_t fs_type;   /* FS_TYPE_*, from a superblock probe */
    uint32_t sector_bytes;
    uint32_t flags;     /* BLOCK_DESCRIPTOR_FLAG_* */
    uint64_t lba_start; /* absolute on the underlying device */
    uint64_t lba_count;
    uint8_t type_guid[16]; /* GPT partition type; zero unless scheme is GPT */
    uint8_t part_guid[16]; /* PARTUUID; zero unless scheme is GPT */
    uint8_t mbr_type;      /* MBR partition type byte; zero unless scheme is MBR */
    /* Pads the fixed head to 88 bytes. The size is deliberate: every field
     * already sits at its natural alignment, and a total that is a multiple of 8
     * means a compiler adds no tail padding either -- so the packed layout here
     * and the naturally-aligned Zig `extern struct` mirror describe the same
     * bytes. Without it the two disagree by 4 bytes at the tail, which no
     * field-by-field review would show. */
    uint8_t reserved[7];
    char label[BLOCK_DESCRIPTOR_LABEL_MAX];     /* PARTLABEL, UTF-8, NUL-terminated */
    char canonical_id[BLOCK_DESCRIPTOR_ID_MAX]; /* NUL-terminated */
} wasmos_block_descriptor_t;

/* The layout is an ABI shared with src/libc/zig/driver.zig, which mirrors it as
 * an extern struct. Pinning the size here means a field added on one side and
 * forgotten on the other fails the build instead of shifting every field past
 * it. tests/unit/test_block_descriptor.c pins the individual offsets. */
_Static_assert(sizeof(wasmos_block_descriptor_t) ==
                   88u + BLOCK_DESCRIPTOR_LABEL_MAX + BLOCK_DESCRIPTOR_ID_MAX,
               "wasmos_block_descriptor_t layout changed; update BlockDescriptor in "
               "src/libc/zig/driver.zig to match");

/* FNV-1a 32 over a NUL-terminated string: the service-class INSTANCE a provider
 * registers under, derived from whatever string identifies it.
 *
 * The instance is a FINGERPRINT, not an encoding -- nothing may be decoded back
 * out of it. That is the point: an instance that spelled out (backend, unit)
 * had to be redefined the moment a partition needed addressing, and would need
 * redefining again for whatever comes after. A provider that hashes its own
 * identity string needs nothing to allocate an instance for it, and two
 * providers cannot disagree about which is which.
 *
 * FNV-1a rather than the SHA-256 behind block_device_record_t.hash_id because
 * several languages must agree on the value for the same string -- C here, Zig
 * in driver.zig -- and this is an index key, not a security primitive. A
 * collision is not silent: service_class_registry_add refuses a second owner for
 * a live (class, instance), so two providers hashing alike fail the later
 * registration instead of aliasing.
 *
 * Mirrors driver.zig's fingerprint(). Returns 0 only for a NULL or empty string,
 * which no identity is. */
static inline uint32_t wasmos_class_instance_fingerprint(const char* text) {
    uint32_t hash = 2166136261u; /* FNV offset basis */
    uint32_t i;
    if (!text || text[0] == '\0') {
        return 0u;
    }
    for (i = 0u; text[i] != '\0'; ++i) {
        hash ^= (uint32_t)(uint8_t)text[i];
        hash *= 16777619u; /* FNV prime */
    }
    return hash;
}

/* The `block` service class instance of a device whose canonical id is `id`.
 * Named separately from the generic form because the `block` class fixes WHICH
 * string a provider hashes -- its canonical id and nothing else -- and a call
 * site that spells that intent cannot quietly start hashing something else. */
static inline uint32_t wasmos_block_fingerprint(const char* id) {
    return wasmos_class_instance_fingerprint(id);
}

/* Build the service NAME a filesystem backend registers, for one serving `mount`.
 *
 * `<prefix><mount>` when that fits, and `<prefix>` followed by eight hex digits
 * of the mount path's fingerprint when it does not. The readable form is not a
 * convenience: the kernel's panic dump resolves a parked endpoint through
 * pm_service_name_for_endpoint, and that name is the ONLY copy of a mount's
 * identity the kernel holds. Everything else about a mount -- its path, its
 * filesystem type, its table slot -- lives in fs_manager's linear memory, which
 * a dump cannot read and must not try to ask for, since fs_manager may be the
 * wedged process the dump exists to diagnose.
 *
 * The fallback exists because a mount path may be longer than a name: the path
 * is bounded by FSMGR_MOUNT_PATH_MAX and the name by WASMOS_SVC_NAME_MAX, so a
 * deep path would otherwise be truncated -- and two paths agreeing over the
 * truncated width would claim one name, with the second backend refused and its
 * mount failing on the spawn deadline. A fingerprint cannot collide that way,
 * and costs identification only for a path too deep to name.
 *
 * `out_cap` counts the terminating NUL. Mirrors driver.zig's
 * serviceNameFromMount, which must produce the same bytes for the same input.
 * Returns the length written, or 0 when `out_cap` cannot hold even the fallback
 * form (in which case `out` is left empty). */
static inline uint32_t wasmos_svc_name_from_mount(char* out, uint32_t out_cap, const char* prefix,
                                                  const char* mount) {
    uint32_t plen = 0u;
    uint32_t mlen = 0u;
    uint32_t n = 0u;
    uint32_t i;
    uint32_t hash;

    if (!out || out_cap == 0u) {
        return 0u;
    }
    out[0] = '\0';
    if (!prefix || !mount) {
        return 0u;
    }
    while (prefix[plen] != '\0') {
        plen++;
    }
    while (mount[mlen] != '\0') {
        mlen++;
    }
    /* Eight hex digits plus the NUL is the shortest this can ever be. */
    if (plen + 8u + 1u > out_cap) {
        return 0u;
    }
    for (i = 0u; i < plen; ++i) {
        out[n++] = prefix[i];
    }
    if (plen + mlen + 1u <= out_cap) {
        for (i = 0u; i < mlen; ++i) {
            out[n++] = mount[i];
        }
        out[n] = '\0';
        return n;
    }
    hash = wasmos_class_instance_fingerprint(mount);
    for (i = 0u; i < 8u; ++i) {
        uint32_t nibble = (hash >> (28u - 4u * i)) & 0xFu;
        out[n++] = (char)(nibble < 10u ? ('0' + (int)nibble) : ('a' + (int)(nibble - 10u)));
    }
    out[n] = '\0';
    return n;
}

/* One VOLUME -- a thing with a filesystem on it. Carried in a transfer buffer by
 * VOLUME_IPC_IDENTIFY_RESP; see abi/opcodes.yaml for that argument encoding.
 *
 * A volume is not a block device, and the two classes answer different
 * questions. `block` answers "what storage exists", which does not settle what
 * can be MOUNTED in either direction: a partition-table entry may hold no
 * filesystem, and a disk with no table may hold one. Mount policy matching on
 * `block` therefore has to name disks and units, which is the thing it is trying
 * to stop doing. A raw formatted disk and a formatted partition are both one
 * volume here, and above this layer partition-ness is not visible.
 *
 * This descriptor carries no way to read the volume, deliberately.
 * `backing_instance` names the `block` device underneath and a client talks to
 * that directly, so the volume manager stays out of the I/O path -- unlike the
 * partition manager, which proxies every transfer because it has to rebase them.
 *
 * `canonical_id` is `volume:` prefixed to the backing device's canonical id
 * (`volume:block:ata:0p1`), so it is DERIVED rather than allocated and is the
 * same string every boot. The `volume` class instance is
 * wasmos_block_fingerprint() of it, exactly as a `block` instance is a
 * fingerprint of its own id.
 *
 * A reader MUST reject a `version` it does not know instead of reading the
 * fields it recognizes. */
typedef struct __attribute__((packed)) {
    uint32_t version; /* VOLUME_DESCRIPTOR_VERSION */
    uint32_t fs_type; /* FS_TYPE_*, from a recogniser */
    /* The `block` class instance this volume sits on. A client reads the volume
     * by addressing THIS, never by addressing the volume manager. */
    uint32_t backing_instance;
    uint32_t flags;                              /* VOLUME_DESCRIPTOR_FLAG_* */
    uint64_t lba_start;                          /* offset within the backing device */
    uint64_t lba_count;                          /* the volume's size, in sectors */
    uint32_t sector_bytes;                       /* copied from the backing device */
    uint32_t uuid_len;                           /* bytes of `uuid` the format defines */
    uint8_t uuid[VOLUME_DESCRIPTOR_UUID_MAX];    /* zero-padded; see uuid_len */
    char label[VOLUME_DESCRIPTOR_LABEL_MAX];     /* NUL-terminated; empty unless HAS_LABEL */
    char canonical_id[VOLUME_DESCRIPTOR_ID_MAX]; /* NUL-terminated */
} wasmos_volume_descriptor_t;

/* Pinned on the same terms as wasmos_block_descriptor_t: every field sits at its
 * natural alignment and the total is a multiple of 8, so the packed layout here
 * and the naturally-aligned Zig `extern struct` mirror describe the same bytes.
 * A field added on one side and forgotten on the other fails the build rather
 * than shifting every field past it. */
_Static_assert(sizeof(wasmos_volume_descriptor_t) == 40u + VOLUME_DESCRIPTOR_UUID_MAX +
                                                         VOLUME_DESCRIPTOR_LABEL_MAX +
                                                         VOLUME_DESCRIPTOR_ID_MAX,
               "wasmos_volume_descriptor_t layout changed; update VolumeDescriptor in "
               "src/libc/zig/driver.zig to match");

/* Message-signalled interrupt style a PCI function supports, reported by
 * PCI_IPC_MSI_QUERY. MSI-X wins when a device offers both: it addresses each
 * vector independently, where plain MSI needs one naturally-aligned block of
 * consecutive vectors and so is limited to a single message here. */
enum { WASMOS_PCI_MSI_KIND_NONE = 0, WASMOS_PCI_MSI_KIND_MSI = 1, WASMOS_PCI_MSI_KIND_MSIX = 2 };

/* arg0 of WASMOS_IPC_SHUTDOWN_REQ: why the participant is being quiesced. HALT
 * and REBOOT are the machine going down, and a participant quiesces the same way
 * for both -- the distinction is for one that wants to skip work a reboot makes
 * pointless, not for one that persists state.
 *
 * UNMOUNT is narrower and is NOT the machine going down: fs-manager sends it to
 * ONE filesystem backend whose mount is being removed while the system keeps
 * running (FSMGR_IPC_UNMOUNT_REQ). The quiesce owed is the same -- flush, then
 * answer WASMOS_IPC_SHUTDOWN_DONE -- but a backend that receives it is losing
 * its place in the namespace rather than its machine, so anything it would skip
 * "because we are going down anyway" it must still do. */
enum {
    WASMOS_SHUTDOWN_REASON_HALT = 0,
    WASMOS_SHUTDOWN_REASON_REBOOT = 1,
    WASMOS_SHUTDOWN_REASON_UNMOUNT = 2
};

/* One physical-address window a driver is permitted to program a device to DMA
 * into or out of. `base` is a physical address and `length` a byte count; the
 * pair is the whole authority, so a driver cannot hand its device an address
 * outside every granted window. */
typedef struct __attribute__((packed)) {
    uint64_t base;
    uint64_t length;
} wasmos_dma_window_t;

/* Kinds of a granted register window (wasmos_region_grant_t). */
enum { WASMOS_REGION_GRANT_IO = 0, WASMOS_REGION_GRANT_MMIO = 1 };

/* One register window a spawn profile grants: `length` I/O ports starting at
 * port `base` (WASMOS_REGION_GRANT_IO; base + length - 1 <= 0xFFFF), or
 * `length` bytes of device memory starting at physical address `base`
 * (WASMOS_REGION_GRANT_MMIO; base and length page-aligned). length is never 0.
 *
 * A driver needs more than one whenever its device's registers are not
 * contiguous: legacy IDE is the case that forced this -- the task file sits at
 * the fixed ISA ports (0x1F0/0x3F6) while its bus-master registers live in a
 * firmware-assigned BAR (0xC040 on QEMU's PIIX). Covering both with a single
 * range would span every port in between, which is where other devices live.
 * A grant's position in the profile IS the region index the driver addresses
 * (io_region_* host calls), so a profile is never reordered or shortened. */
typedef struct __attribute__((packed)) {
    uint32_t kind;   /* WASMOS_REGION_GRANT_* */
    uint32_t length; /* ports (IO) or bytes (MMIO) */
    uint64_t base;   /* first port (IO) or physical address (MMIO) */
} wasmos_region_grant_t;

/* Windows one spawn profile may carry. Small on purpose: a driver that needs
 * more than a handful of disjoint register windows is describing a device this
 * model does not fit. */
#define WASMOS_REGION_LIMIT 4u

/* One device acpi-bus found in the firmware's ACPI namespace, published with
 * DEVMGR_PUBLISH_ACPI_DEVICE_DESC. A descriptor rather than argument words
 * because a device is named by a string _HID and its resources are several
 * register windows and an interrupt identifier (a GIC GSIV reaches 1019), which
 * four words cannot carry.
 *
 * class_code/subclass/prog_if are the PCI class the device presents to rules
 * (acpi-bus maps each recognised _HID onto one), so a rule matches a 16550 and
 * a PL011 alike as a serial controller and the driver tells them apart by hid.
 * windows[] are the device's _CRS register windows in the order the firmware
 * lists them, as region grants, so device-manager grants them in that order and
 * a driver addresses them by that index (io_region_* host calls); an MMIO
 * window is as the firmware gives it and is page-rounded when granted.
 * path is the device's absolute namespace path (\_SB_.COM1), or for a board
 * device, which has no namespace node, "board:<HID>@<MMIO base>"
 * (board:PL031@09010000); it is the part of its record identity after "acpi:"
 * (docs/architecture/43-device-lifecycle.md, "Identity per subsystem"), never
 * empty, and a device whose path does not fit is not published. Extensible the way the PCI
 * descriptor is: bump the version and append fields. */
#define WASMOS_ACPI_DEVICE_DESC_VERSION 2u
/* Bytes for an ACPI device's namespace path, NUL included: what a record
 * identity leaves after its "acpi:" prefix. */
#define WASMOS_ACPI_PATH_MAX (DEVMGR_IDENTITY_MAX - 5u)
/* An 8-character _HID ("ARMH0011", "PNP0501") plus its NUL. */
#define WASMOS_ACPI_HID_MAX 9u
/* irq value for a device whose resources name no interrupt. */
#define WASMOS_ACPI_NO_IRQ 0xFFFFFFFFu
/* flags: the firmware names this device as the console (the ACPI SPCR
 * table's base address is one of its register windows). */
#define WASMOS_ACPI_DEVICE_CONSOLE 0x1u
/* flags: the firmware names a console at all (an SPCR table exists), so a
 * device without WASMOS_ACPI_DEVICE_CONSOLE is known NOT to be it. Without this
 * bit the firmware said nothing and a driver keeps its own default. */
#define WASMOS_ACPI_DEVICE_CONSOLE_KNOWN 0x2u

typedef struct __attribute__((packed)) {
    uint32_t version; /* = WASMOS_ACPI_DEVICE_DESC_VERSION */
    uint32_t flags;   /* WASMOS_ACPI_DEVICE_* */
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t reserved0;
    char hid[WASMOS_ACPI_HID_MAX]; /* NUL-terminated */
    uint8_t reserved1[3];
    uint32_t irq; /* interrupt identifier (ISA line or GSIV), or WASMOS_ACPI_NO_IRQ */
    uint32_t window_count;
    wasmos_region_grant_t windows[WASMOS_REGION_LIMIT];
    char path[WASMOS_ACPI_PATH_MAX]; /* NUL-terminated (version 2) */
} wasmos_acpi_device_desc_t;

/* --- Device records (docs/architecture/43-device-lifecycle.md) -------------
 * A record is named by (identity, generation): the identity is the place the
 * device occupies, derived by its publisher from the bus; the generation is
 * the device manager's serial for one arrival at that place, never reused
 * while the system runs. Every descriptor below travels in a transfer buffer
 * its sender owns (arg0=buffer_id arg1=offset arg2=size). */

/* DEVMGR_UNPUBLISH_DEVICE_DESC: remove one record. `kind` is one
 * DEVMGR_RECORD_KIND_* bit; `generation` is the record's, or 0 for the live
 * record of that identity; `identity` is NUL-terminated and identity_len
 * counts its bytes without the NUL. Lent READ to the device manager. */
typedef struct {
    uint32_t version; /* DEVMGR_UNPUBLISH_DESC_VERSION */
    uint32_t kind;
    uint32_t generation;
    uint32_t identity_len;
    char identity[DEVMGR_IDENTITY_MAX];
} wasmos_devmgr_unpublish_desc_t;
_Static_assert(sizeof(wasmos_devmgr_unpublish_desc_t) == 16u + DEVMGR_IDENTITY_MAX,
               "wasmos_devmgr_unpublish_desc_t is part of the DEVMGR_UNPUBLISH_DEVICE_DESC ABI");

/* DEVMGR_SUBSCRIBE_REQ and DEVMGR_UNSUBSCRIBE_REQ: `notify_endpoint` is an
 * endpoint the subscriber owns, which DEVMGR_EVENT_NOTIFY is sent to for every
 * record whose kind is in `kind_mask` (DEVMGR_RECORD_KIND_* bits). Lent READ. */
typedef struct {
    uint32_t version; /* DEVMGR_SUBSCRIBE_DESC_VERSION */
    uint32_t kind_mask;
    int32_t notify_endpoint;
} wasmos_devmgr_subscribe_desc_t;
_Static_assert(sizeof(wasmos_devmgr_subscribe_desc_t) == 12u,
               "wasmos_devmgr_subscribe_desc_t is part of the DEVMGR_SUBSCRIBE_REQ ABI");

/* DEVMGR_LIST_RECORDS_REQ: this descriptor, followed by room for `capacity`
 * wasmos_devmgr_record_entry_t, lent READ|WRITE. The device manager writes up
 * to `capacity` entries for the records whose kind is in `kind_mask` and whose
 * generation is above `cursor`, in generation order -- or only the record of
 * `generation` when it is not 0 -- then fills the outputs. A caller whose
 * count reached capacity asks again from next_cursor for the rest. */
typedef struct {
    uint32_t version;     /* DEVMGR_LIST_DESC_VERSION */
    uint32_t kind_mask;   /* in: DEVMGR_RECORD_KIND_* bits */
    uint32_t generation;  /* in: 0 for every record, else only this one */
    uint32_t cursor;      /* in: the last generation already seen; 0 from the start */
    uint32_t capacity;    /* in: entries that fit after this descriptor */
    uint32_t total;       /* out: live records matching kind_mask */
    uint32_t count;       /* out: entries written */
    uint32_t next_cursor; /* out: the cursor that continues after them */
    uint32_t sequence;    /* out: the event sequence at the listing */
} wasmos_devmgr_list_desc_t;
_Static_assert(sizeof(wasmos_devmgr_list_desc_t) == 36u,
               "wasmos_devmgr_list_desc_t is part of the DEVMGR_LIST_RECORDS_REQ ABI");

/* One live record in a DEVMGR_LIST_RECORDS_REQ answer. */
typedef struct {
    uint32_t kind;                      /* one DEVMGR_RECORD_KIND_* bit */
    uint32_t generation;                /* the record's generation */
    uint32_t publisher_pid;             /* the process that published it */
    uint32_t drivers;                   /* drivers running for it */
    char identity[DEVMGR_IDENTITY_MAX]; /* NUL-terminated */
} wasmos_devmgr_record_entry_t;
_Static_assert(sizeof(wasmos_devmgr_record_entry_t) == 16u + DEVMGR_IDENTITY_MAX,
               "wasmos_devmgr_record_entry_t is part of the DEVMGR_LIST_RECORDS_REQ ABI");

/* The TLS CA roots the keyring writes into the caller's buffer
 * (KEYRING_IPC_CA_ROOTS_REQ), laid out as this header, then `count`
 * wasmos_keyring_ca_root_t entries, then the roots' DER bytes. Every offset
 * counts from the start of the header; every root lies whole inside `size`,
 * which is the number of bytes written. A reader that finds a `version` it
 * does not know reads nothing else. */
#define WASMOS_KEYRING_CA_STORE_VERSION 1u
typedef struct {
    uint32_t version;    /* WASMOS_KEYRING_CA_STORE_VERSION */
    uint32_t generation; /* the load that filled the store, from 1 */
    uint32_t count;      /* roots, at least 1 */
    uint32_t size;       /* bytes of header, table and DER */
} wasmos_keyring_ca_store_t;
_Static_assert(sizeof(wasmos_keyring_ca_store_t) == 16u,
               "wasmos_keyring_ca_store_t is part of the KEYRING_IPC_CA_ROOTS_REQ ABI");

/* One root of the store: an X.509 certificate, DER, `length` bytes at
 * `offset`. */
typedef struct {
    uint32_t offset;
    uint32_t length;
} wasmos_keyring_ca_root_t;
_Static_assert(sizeof(wasmos_keyring_ca_root_t) == 8u,
               "wasmos_keyring_ca_root_t is part of the KEYRING_IPC_CA_ROOTS_REQ ABI");

/* The DMA half of a spawn profile. `direction_flags` is a mask of
 * WASMOS_DMA_DIR_*; `max_bytes` bounds a single mapping; `window_count` is how
 * many wasmos_dma_window_t entries follow the variable-length tail described
 * below. A window_count of 0 with a non-zero direction_flags grants no windows,
 * so it authorises nothing in practice. */
typedef struct __attribute__((packed)) {
    uint32_t direction_flags;
    uint32_t max_bytes;
    uint32_t window_count;
    /* bus << 8 | device << 3 | function, valid with DEVMGR_CAP_PCI_FUNCTION and
     * independent of DEVMGR_CAP_DMA; 0 otherwise. */
    uint32_t pci_function;
} wasmos_spawn_dma_caps_t;

/* Interrupts one spawn profile may grant. */
#define WASMOS_IRQ_GRANT_LIMIT 4u

/* Descriptor-based spawn capabilities, the only form a spawn grants hardware
 * access with: a fixed header, then region_count region grants, then
 * dma.window_count DMA windows, then irq_count interrupt identifiers (uint32_t
 * each) -- order matters, both sides walk it positionally.
 *
 * An interrupt identifier is the architecture's own name for an interrupt, the
 * value the irq_route_ipc / irq_ack / irq_unroute / irq_configure host calls
 * take as irq_line: an ISA line (0..15) on x86_64, a GIC SPI INTID (32..1019)
 * on aarch64. A list rather than a bitmask, because the second kind does not
 * fit one.
 *
 * An I/O grant needs DEVMGR_CAP_IO_PORT, an MMIO grant DEVMGR_CAP_MMIO_MAP and
 * an interrupt DEVMGR_CAP_IRQ; a grant whose capability is missing refuses the
 * whole descriptor rather than being dropped, since dropping a region would
 * renumber every grant after it. */
typedef struct __attribute__((packed)) {
    uint32_t cap_flags;
    uint16_t region_count;
    uint16_t irq_count;
    wasmos_spawn_dma_caps_t dma;
    /* wasmos_region_grant_t regions[region_count];
     * wasmos_dma_window_t windows[dma.window_count];
     * uint32_t irqs[irq_count]; */
} wasmos_spawn_caps_v2_t;

/* Total bytes a wasmos_spawn_caps_v2_t with the given tail lengths occupies:
 * the fixed header plus the three variable arrays, in the order the struct
 * comment gives. Use it to size the buffer before writing and to bounds-check
 * one before reading; the counts must be the ones stored in the header
 * (region_count, dma.window_count, irq_count), or the computed size will not
 * describe the actual layout. Pass simple values: the macro is
 * unparenthesised in the usual way. The result is a uint32_t, as every length
 * field it is compared with is. */
#define WASMOS_SPAWN_CAPS_V2_SIZE(region_count, window_count, irq_count)                           \
    ((uint32_t)sizeof(wasmos_spawn_caps_v2_t) +                                                    \
     ((uint32_t)(region_count) * (uint32_t)sizeof(wasmos_region_grant_t)) +                        \
     ((uint32_t)(window_count) * (uint32_t)sizeof(wasmos_dma_window_t)) +                          \
     ((uint32_t)(irq_count) * (uint32_t)sizeof(uint32_t)))
_Static_assert(WASMOS_SPAWN_CAPS_V2_SIZE(WASMOS_REGION_LIMIT, 1, WASMOS_IRQ_GRANT_LIMIT) <=
                   SUPERVISOR_CAPS_MAX,
               "a submission's caps must fit every region a driver may declare, the "
               "DMA window device-manager grants and every interrupt");

/* Stable indices naming the fields of an IPC message, for code that addresses
 * them positionally rather than by struct member. The order is NOT the struct's
 * declaration order -- arg2/arg3 sit at 6/7, after source and destination,
 * because they were appended -- so this enum is the authority, not the layout of
 * nd_ipc_message_t. */
enum {
    WASMOS_IPC_FIELD_TYPE = 0,
    WASMOS_IPC_FIELD_REQUEST_ID = 1,
    WASMOS_IPC_FIELD_ARG0 = 2,
    WASMOS_IPC_FIELD_ARG1 = 3,
    WASMOS_IPC_FIELD_SOURCE = 4,
    WASMOS_IPC_FIELD_DESTINATION = 5,
    WASMOS_IPC_FIELD_ARG2 = 6,
    WASMOS_IPC_FIELD_ARG3 = 7
};

#endif
