//! chan.zig — Zig face of wasmos/chan.h, the completion-channel library
//! (docs/architecture/33-completion-ports.md). The records below are the ones
//! both sides read and write in shared memory, field for field as the C header
//! declares them; the library itself is the C core (src/libsys/common/chan.c),
//! which a Zig guest links rather than ports, so the validation that guards
//! against a hostile peer exists once.

/// The open descriptor's magic, 'CHAN' as a little-endian u32.
pub const OPEN_MAGIC: u32 = 0x4E414843;
pub const OPEN_VERSION: u16 = 1;
pub const OPEN_BYTES: u16 = 80;
/// The close record's and the close acknowledgement's opcode (token 0).
pub const CLOSE: u32 = 0xFFFFFFFF;
/// `Request.result_target`.
pub const RESULT_INLINE: u32 = 0;
pub const RESULT_SLICE: u32 = 1;
pub const RESULT_ATTACHED: u32 = 2;

/// One submission record's header (wasmos_chan_request_t), followed in its
/// ring record by `length` payload bytes.
pub const Request = extern struct {
    token: u32,
    opcode: u32,
    length: u32,
    result_target: u32,
    result_max: u32,
    result_buffer_id: u32,
    result_offset: u32,
};

/// One completion slot's header (wasmos_chan_completion_t), followed in the
/// slot by the channel's inline result bytes.
pub const Completion = extern struct {
    token: u32,
    opcode: u32,
    status: i32,
    result_length: u32,
    reply: [4]u32,
};

/// The open descriptor (wasmos_chan_open_t): the client fills the request
/// half, the service the response half, `status` last.
pub const Open = extern struct {
    magic: u32,
    version: u16,
    bytes: u16,
    protocol: u32,
    sq_buffer_id: u32,
    cq_buffer_id: u32,
    result_buffer_id: u32,
    sq_bytes: u32,
    cq_entries: u32,
    inline_bytes: u32,
    max_request: u32,
    result_bytes: u32,
    client_doorbell: u32,
    status: i32,
    service_doorbell: u32,
    limit_sq_bytes: u32,
    limit_cq_entries: u32,
    limit_inline_bytes: u32,
    limit_max_request: u32,
    limit_result_bytes: u32,
    limit_channels: u32,
};

comptime {
    if (@sizeOf(Request) != 28) @compileError("chan.Request is not wasmos_chan_request_t");
    if (@sizeOf(Completion) != 32) @compileError("chan.Completion is not wasmos_chan_completion_t");
    if (@sizeOf(Open) != OPEN_BYTES) @compileError("chan.Open is not wasmos_chan_open_t");
}
