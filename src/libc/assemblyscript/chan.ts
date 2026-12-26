// chan.ts - the completion-channel client records of wasmos/chan.h for
// AssemblyScript (docs/architecture/33-completion-ports.md, "Records"): the
// submission record header a client writes, the completion slot header it
// reads, and the open descriptor it fills and reads back. Each record lives in
// linear memory at an address the caller passes; the field offsets are the C
// header's, little-endian with no padding. A service is written against the C
// library, whose validation of a hostile peer exists once; this is the client
// half's layout only.

// The open descriptor's magic, 'CHAN' as a little-endian u32.
export const CHAN_OPEN_MAGIC: u32 = 0x4e414843;
export const CHAN_OPEN_VERSION: u16 = 1;
export const CHAN_OPEN_BYTES: u32 = 80;
// The close record's and the close acknowledgement's opcode (token 0).
export const CHAN_CLOSE: u32 = 0xffffffff;
// Where a request's result goes (ChanRequest.resultTarget).
export const CHAN_RESULT_INLINE: u32 = 0;
export const CHAN_RESULT_SLICE: u32 = 1;
export const CHAN_RESULT_ATTACHED: u32 = 2;

// Bytes of a submission record header and of a completion slot header.
export const CHAN_REQUEST_BYTES: u32 = 28;
export const CHAN_COMPLETION_BYTES: u32 = 32;


@unmanaged
/** wasmos_chan_request_t: one submission record's header, followed in its
 * ring record by `length` payload bytes. */
export class ChanRequest {
    token: u32;
    opcode: u32;
    length: u32;
    resultTarget: u32;
    resultMax: u32;
    resultBufferId: u32;
    resultOffset: u32;
}


@unmanaged
/** wasmos_chan_completion_t: one completion slot's header, followed in the
 * slot by the channel's inline result bytes. */
export class ChanCompletion {
    token: u32;
    opcode: u32;
    status: i32;
    resultLength: u32;
    reply0: u32;
    reply1: u32;
    reply2: u32;
    reply3: u32;
}


@unmanaged
/** wasmos_chan_open_t: the client fills the request half; the service the
 * response half, `status` last. */
export class ChanOpen {
    magic: u32;
    version: u16;
    bytes: u16;
    protocol: u32;
    sqBufferId: u32;
    cqBufferId: u32;
    resultBufferId: u32;
    sqBytes: u32;
    cqEntries: u32;
    inlineBytes: u32;
    maxRequest: u32;
    resultBytes: u32;
    clientDoorbell: u32;
    status: i32;
    serviceDoorbell: u32;
    limitSqBytes: u32;
    limitCqEntries: u32;
    limitInlineBytes: u32;
    limitMaxRequest: u32;
    limitResultBytes: u32;
    limitChannels: u32;
}

/** Byte sizes of the fs requests' SQ payloads (wasmos_driver_abi.h). */
export const FS_PATH_REQ_BYTES: i32 = 16;
export const FS_FD_REQ_BYTES: i32 = 16;
export const FS_WRITE_REQ_BYTES: i32 = 16;
export const FS_READDIR_REQ_BYTES: i32 = 8;


@unmanaged
/** wasmos_fs_path_req_t: OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK,
 * CHDIR, READLINK, READ_PATH. Followed by pathLen path bytes; RENAME and
 * SYMLINK add a NUL and secondLen bytes. openerContext is 0 on the client
 * hop. */
export class FsPathReq {
    pathLen: u32;
    flags: u32;
    secondLen: u32;
    openerContext: u32;
}


@unmanaged
/** wasmos_fs_fd_req_t: READ, SEEK, CLOSE. A READ's count is the request's
 * resultMax; arg1 and arg2 are SEEK's, else 0. */
export class FsFdReq {
    fd: u32;
    arg1: u32;
    arg2: u32;
    reserved: u32;
}


@unmanaged
/** wasmos_fs_write_req_t: WRITE. Followed by length bytes when dataBufferId
 * is 0; else the bytes are in a buffer lent READ to the receiver. */
export class FsWriteReq {
    fd: u32;
    length: u32;
    dataBufferId: u32;
    dataOffset: u32;
}


@unmanaged
/** wasmos_fs_readdir_req_t: READDIR. pathLen 0 on the client hop (the working
 * directory); on the backend hop the mount-relative path follows. */
export class FsReaddirReq {
    cursor: u32;
    pathLen: u32;
}
