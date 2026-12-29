import {
    WASMOS_ERR_CHAN_CLOSED,
    WASMOS_ERR_FS_BACKEND_IPC,
    WASMOS_ERR_FS_BAD_ARGS,
    WASMOS_ERR_FS_BUFFER,
    WASMOS_ERR_FS_NOT_READY,
    WASMOS_ERR_FS_PATH_TOO_LONG,
    WASMOS_ERR_FS_SPAN_TOO_SMALL,
    WASMOS_INVAL,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
} from "./wasmos_status";
import {
    CHAN_CLOSED,
    CHAN_OPEN,
    CHAN_OPENING,
    CHAN_PROTOCOL_FS,
    CHAN_READ,
    CHAN_WRITE,
    ChanOp,
    ChanOpCallback,
    ChanParams,
    ChanStatusCallback,
    Channel,
    FS_FD_REQ_BYTES,
    FS_PATH_REQ_BYTES,
    FS_READDIR_REQ_BYTES,
    FS_WRITE_REQ_BYTES,
    FsFdReq,
    FsPathReq,
    FsReaddirReq,
    FsWriteReq,
} from "./chan";
import {EventLoop, IpcMessage, OnMessage} from "./eventloop";

const FS_IPC_OPEN_REQ: i32 = 0x400;
const FS_IPC_READ_REQ: i32 = 0x401;
const FS_IPC_WRITE_REQ: i32 = 0x406;
const FS_IPC_CLOSE_REQ: i32 = 0x402;
const FS_IPC_STAT_REQ: i32 = 0x403;
const FS_IPC_SEEK_REQ: i32 = 0x405;
const FS_IPC_UNLINK_REQ: i32 = 0x407;
const FS_IPC_MKDIR_REQ: i32 = 0x408;
const FS_IPC_RMDIR_REQ: i32 = 0x409;
const FS_IPC_READDIR_REQ: i32 = 0x410;
const FS_IPC_SYMLINK_REQ: i32 = 0x416;
const FS_IPC_READLINK_REQ: i32 = 0x417;
/** FS_PATH_NOFOLLOW (abi/constants.yaml): STAT reports a final link itself. */
const FS_PATH_NOFOLLOW: i32 = 0x20000;

/*
 * One wasmos_ipc_message_t (abi/hostcalls.yaml ipc_recv_messages): eight i32
 * words, type, request_id, arg0..arg3, source, destination. A receive writes
 * the whole message into IPC_RECV_SCRATCH in one host call and the fields are
 * loaded from there; the scratch is static, so receiving allocates nothing.
 */
const IPC_MESSAGE_BYTES: i32 = 32;
const IPC_MSG_TYPE: usize = 0;
const IPC_MSG_REQUEST_ID: usize = 4;
const IPC_MSG_ARG0: usize = 8;
const IPC_MSG_ARG1: usize = 12;
const IPC_MSG_ARG2: usize = 16;
const IPC_MSG_ARG3: usize = 20;
const IPC_MSG_SOURCE: usize = 24;
const IPC_MSG_DESTINATION: usize = 28;
const IPC_RECV_SCRATCH: usize = memory.data(IPC_MESSAGE_BYTES, 4);

/* Word `offset` of the message the last receive wrote. */
function ipcScratch(offset: usize): i32 {
    return load<i32>(IPC_RECV_SCRATCH + offset);
}

/*
 * SEEK_SET / SEEK_CUR / SEEK_END are the whence values for File.seek: the new
 * offset is measured from the start of the file, from the current offset, or
 * from the file size. The FS backend refuses a resulting offset outside
 * [0, size], so seeking past the end fails instead of extending the file.
 *
 * S_IFMT masks the file-type bits of FileStat.mode, POSIX-valued: S_IFREG,
 * S_IFDIR, or S_IFLNK, which only fs.lstat reports; fs.stat follows a link to
 * what it names. Everything else is masked off.
 *
 * O_RDONLY..O_NOFOLLOW are POSIX-valued open flags. Bit 0 is the access mode
 * (O_RDONLY or O_WRONLY); O_APPEND, O_CREAT and O_TRUNC are modifiers the FS
 * backend accepts only alongside O_WRONLY. O_NOFOLLOW, valid with either,
 * refuses a symbolic link named by the last component (FS_PATH_NOFOLLOW). There
 * is no read/write mode: any other bit is rejected.
 */
export const SEEK_SET: i32 = 0;
export const SEEK_CUR: i32 = 1;
export const SEEK_END: i32 = 2;
export const S_IFMT: i32 = 0xf000;
export const S_IFREG: i32 = 0x8000;
export const S_IFDIR: i32 = 0x4000;
export const S_IFLNK: i32 = 0xa000;
/** A character device: a sysfs stream such as /dev/null (no size). */
export const S_IFCHR: i32 = 0x2000;
export const O_RDONLY: i32 = 0;
export const O_WRONLY: i32 = 1;
export const O_APPEND: i32 = 0x0008;
export const O_CREAT: i32 = 0x0040;
export const O_TRUNC: i32 = 0x0200;
export const O_NOFOLLOW: i32 = 0x20000;


@external("wasmos", "console_write") declare function console_write(ptr: i32, len: i32): i32;


@external("wasmos", "console_read") declare function console_read(ptr: i32, len: i32): i32;


@external("wasmos", "proc_exit") declare function proc_exit(status: i32): i32;


@external("wasmos", "ipc_create_endpoint") declare function ipc_create_endpoint(): i32;


@external("wasmos", "ipc_send")
declare function ipc_send(
    destination_endpoint: i32,
    source_endpoint: i32,
    type: i32,
    request_id: i32,
    arg0: i32,
    arg1: i32,
    arg2: i32,
    arg3: i32,
): i32;


@external("wasmos", "ipc_recv_messages")
declare function ipc_recv_messages(endpoint: i32, out: usize, len: i32): i32;


@external("wasmos", "ipc_try_recv_messages")
declare function ipc_try_recv_messages(endpoint: i32, out: usize, len: i32): i32;


@external("wasmos", "ipc_peer_await")
declare function ipc_peer_await(waiter: i32, awaited: i32): i32;


@external("wasmos", "fs_endpoint") declare function fs_endpoint(): i32;

// Object/owner xfer ABI (owner-push): read/write name the object by
// buffer_id; acquire creates an owned buffer and release destroys it.
@external("wasmos", "xfer_buffer_write")
declare function xfer_buffer_write(bufferId: i32, ptr: i32, len: i32, offset: i32): i32;


@external("wasmos", "xfer_buffer_read")
declare function xfer_buffer_read(bufferId: i32, ptr: i32, len: i32, offset: i32): i32;


@external("wasmos", "xfer_buffer_acquire")
declare function xfer_buffer_acquire(minimumSize: i32): i32;


@external("wasmos", "xfer_buffer_release") declare function xfer_buffer_release(bufferId: i32): i32;


@external("wasmos", "spawn_info_buffer") declare function spawn_info_buffer(): i32;


@external("wasmos", "thread_gettid") declare function thread_gettid(): i32;


@external("wasmos", "thread_yield") declare function thread_yield(): i32;


@external("wasmos", "mutex_try_lock") declare function mutex_try_lock(ptr: i32): i32;


@external("wasmos", "mutex_unlock") declare function mutex_unlock(ptr: i32): i32;

let g_fsReplyEndpoint: i32 = -1;
/* The outcome of the last FS request (fsLastError): 0 or a packed code. */
let g_fsLastError: i32 = 0;

/**
 * The outcome of the last FS request, as C's synchronous fs client reports
 * it: 0 after a request that succeeded, else the negative packed code
 * (abi/errors.yaml, generated in wasmos_status.ts) it failed with -- the code
 * the filesystem's completion carried, such as WASMOS_ERR_FS_NOT_FOUND or
 * WASMOS_ERR_FS_BUSY; WASMOS_ERR_FS_NOT_READY when no FS service is
 * registered; WASMOS_PEER_GONE when fs-manager has ended or ends before it
 * answers; the code the fs channel's open was refused with; or
 * WASMOS_ERR_FS_BAD_ARGS / WASMOS_ERR_FS_PATH_TOO_LONG for a path no request
 * can carry.
 */
export function fsLastError(): i32 {
    return g_fsLastError;
}
let g_ipcReplyEndpoint: i32 = -1;
let g_ipcRequestId: i32 = 1;
let g_startupArgs = new StaticArray<i32>(4);

// Startup contract (mirrors wasmos_spawn_info_t in wasmos_spawn_info.h).
const SPAWN_INFO_MAGIC: u32 = 0x57535049; // 'WSPI'
let g_spawnValid: bool = false;
let g_spawnLoaded: bool = false;
let g_spawnProcEndpoint: i32 = 0;
let g_spawnTty: i32 = 0;
let g_spawnModuleCount: u32 = 0;
let g_spawnModuleIndex: u32 = 0;
let g_spawnArgsOff: u32 = 0;
let g_spawnArgsLen: u32 = 0;

// Lazy + idempotent: works for both wasmos_main apps and initialize-entry
// services/drivers (which never call runMain).
function loadSpawnInfo(): void {
    if (g_spawnLoaded) return;
    g_spawnLoaded = true;
    g_spawnValid = false;
    const bid = spawn_info_buffer();
    if (bid <= 0) return;
    const hdr = new Uint8Array(36);
    if (xfer_buffer_read(bid, hdr.dataStart as i32, 36, 0) != 0) return;
    if (load<u32>(hdr.dataStart) != SPAWN_INFO_MAGIC) return;
    g_spawnProcEndpoint = load<i32>(hdr.dataStart, 12);
    g_spawnTty = load<i32>(hdr.dataStart, 16);
    g_spawnModuleCount = load<u32>(hdr.dataStart, 20);
    g_spawnModuleIndex = load<u32>(hdr.dataStart, 24);
    g_spawnArgsOff = load<u32>(hdr.dataStart, 28);
    g_spawnArgsLen = load<u32>(hdr.dataStart, 32);
    g_spawnValid = true;
}

/**
 * Values the process manager handed this process at spawn time, read from the
 * spawn-info buffer. Every accessor but `arg` loads that buffer on demand, so
 * they work in a service or driver entered through `initialize` as well as in an
 * app that went through runMain; all of them report 0 when the process has no
 * spawn info.
 */
export namespace startup {
    // Legacy accessor: index 0 == proc.endpoint (from spawn-info); 1..3 == 0.
    // Unlike the other accessors this one reads a cache that only runMain fills,
    // so it stays 0 in a service or driver that never calls runMain.
    export function arg(index: i32): i32 {
        if (index < 0 || index >= 4) {
            return 0;
        }
        return unchecked(g_startupArgs[index]);
    }
    /** IPC endpoint of the process manager, for spawn/exit protocol requests. */
    export function procEndpoint(): i32 {
        loadSpawnInfo();
        return g_spawnProcEndpoint;
    }
    /**
     * Id of the controlling TTY the process manager allocated, 0 when none was
     * allocated.
     */
    export function tty(): i32 {
        loadSpawnInfo();
        return g_spawnTty;
    }
    /** Number of boot modules in this process's boot list. */
    export function moduleCount(): u32 {
        loadSpawnInfo();
        return g_spawnModuleCount;
    }
    /** This module's index in that boot list, 0 when not applicable. */
    export function moduleIndex(): u32 {
        loadSpawnInfo();
        return g_spawnModuleIndex;
    }
    /**
     * The spawn-time arguments, as their spawner passed them: the same argv an app entered
     * through runMain receives, for a service or driver entered through
     * `initialize`. Empty when the spawn carried none.
     */
    export function args(): Array<string> {
        loadSpawnInfo();
        return readSpawnArgs();
    }
}


@unmanaged
/**
 * Recursive mutex whose state lives in guest memory and whose arbitration is
 * done by the kernel, laid out like wasmos_mutex_t: `owner_tid` is the thread id
 * of the current owner (0 when unlocked) and `recursion_depth` the number of
 * unmatched acquisitions it holds. Both are written by the kernel, which is why
 * the class is unmanaged -- its object address is passed to the host call.
 *
 * The kernel link tables export no `wasmos.mutex_try_lock` / `mutex_unlock`
 * (FIXME(user-mutex-import) in src/libc/include/wasmos/api.h), so a module that
 * actually calls these fails to instantiate on an unresolved import.
 */
export class Mutex {
    owner_tid: u32;
    recursion_depth: u32;

    /**
     * Resets to the unlocked state. Zeroing a mutex another thread holds loses
     * that ownership, so only init one nobody has locked.
     */
    init(): void {
        this.owner_tid = 0;
        this.recursion_depth = 0;
    }

    /** The calling thread's id, as the kernel records it in `owner_tid`. */
    static currentTid(): i32 {
        return thread_gettid();
    }

    /**
     * One acquisition attempt, never blocking: 0 when the mutex is now held by
     * this thread (raising `recursion_depth` if it already was), 1 when another
     * thread owns it, negative on error.
     */
    tryLock(): i32 {
        return mutex_try_lock(changetype<i32>(this));
    }

    /**
     * Acquires the mutex, yielding the thread between attempts while another
     * owner holds it. Returns what the attempt that ended the wait returned
     * (tryLock): 0 once held, or its negative code. A yield-spin, not a sleep.
     */
    lock(): i32 {
        let rc = this.tryLock();
        while (rc == 1) {
            thread_yield();
            rc = this.tryLock();
        }
        return rc;
    }

    /**
     * Drops one acquisition, releasing the mutex when `recursion_depth` reaches
     * zero. Returns 0 on success, negative when the caller is not the owner.
     */
    unlock(): i32 {
        return mutex_unlock(changetype<i32>(this));
    }
}

function readSpawnArgs(): Array<string> {
    // The argument list in the spawn-info buffer (loaded by loadSpawnInfo):
    // each argument followed by a NUL, spaces included in an argument. At most
    // 256 bytes are read; an argument cut there (no NUL) is dropped whole.
    const result = new Array<string>();
    if (!g_spawnValid || g_spawnArgsLen == 0) {
        return result;
    }
    const bid = spawn_info_buffer();
    if (bid <= 0) {
        return result;
    }
    let n: i32 = <i32>g_spawnArgsLen;
    if (n > 256) n = 256;
    const buf = new Uint8Array(n);
    if (xfer_buffer_read(bid, buf.dataStart as i32, n, <i32>g_spawnArgsOff) != 0) {
        return result;
    }
    let start: i32 = 0;
    for (let i: i32 = 0; i < n; i++) {
        if (unchecked(buf[i]) == 0) {
            result.push(
                String.UTF8.decodeUnsafe(buf.dataStart + <usize>start, <usize>(i - start), false),
            );
            start = i + 1;
        }
    }
    return result;
}

/**
 * Application entry shim: loads the spawn info, hands `entry` the argv parsed
 * from the spawn-info args blob, and reports its return value to the process
 * manager through proc_exit.
 *
 * The four entry-arg registers are ignored -- the process manager passes zeros
 * in them -- and only `startup.arg(0)` is populated, with the process manager
 * endpoint. Argv is the spawn-info argument list (readSpawnArgs), at most 256
 * bytes of it. proc_exit does not return, so the trailing return is unreachable
 * in a live process.
 */
export function runMain(entry: (args: Array<string>) => i32): i32 {
    // Every startup value comes from the spawn-info buffer.
    loadSpawnInfo();
    unchecked((g_startupArgs[0] = g_spawnProcEndpoint));
    unchecked((g_startupArgs[1] = 0));
    unchecked((g_startupArgs[2] = 0));
    unchecked((g_startupArgs[3] = 0));
    const rc = entry(readSpawnArgs());
    proc_exit(rc);
    return rc;
}

function writeBytes(bytes: Uint8Array): bool {
    if (bytes.length == 0) {
        return true;
    }
    return console_write(bytes.dataStart as i32, bytes.length) == 0;
}

function writeStringRaw(text: string): bool {
    const buffer = Uint8Array.wrap(String.UTF8.encode(text, false));
    return writeBytes(buffer);
}

function ensureIpcReplyEndpoint(): i32 {
    if (g_ipcReplyEndpoint >= 0) {
        return g_ipcReplyEndpoint;
    }
    g_ipcReplyEndpoint = ipc_create_endpoint();
    return g_ipcReplyEndpoint;
}

function nextIpcRequestId(): i32 {
    const id = g_ipcRequestId;
    g_ipcRequestId += 1;
    if (g_ipcRequestId < 1) {
        g_ipcRequestId = 1;
    }
    return id;
}

function ensureFsReplyEndpoint(): i32 {
    if (g_fsReplyEndpoint >= 0) {
        return g_fsReplyEndpoint;
    }
    g_fsReplyEndpoint = ipc_create_endpoint();
    return g_fsReplyEndpoint;
}

/**
 * Result of fs.stat: `size` is the file length in bytes, `mode` carries only the
 * S_IFREG / S_IFDIR type bits.
 */
export class FileStat {
    constructor(
        public size: i32 = 0,
        public mode: i32 = 0,
    ) {}
}

/*
 * The filesystem client behind File and fs, the AssemblyScript twin of C's
 * synchronous fs client (src/libsys/wasm/fs_wasm.c; wasmos/libsys.h, "The
 * libsys fs layer" and "The synchronous fs client"; docs/architecture/14-
 * libsys-and-service-runtime.md, "libc File Calls"): an endpoint of its own,
 * an EventLoop over it, and on that loop one fs channel to fs-manager
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager"), opened
 * with libc's params at the first call. A call submits one request and polls
 * the loop -- which parks on the loop's select set -- until the request ends;
 * the caller's own endpoints are never received from. The loop's channel
 * client (chan.ts) ends the request: with its completion, or with
 * WASMOS_PEER_GONE once fs-manager ends, after the completions it published
 * before it ended. A channel that has ended, or a call naming another
 * fs-manager endpoint than the channel's (fs-manager restarted, #817), opens a
 * new channel; one still open to the old endpoint is closed. Before each call
 * the loop is drained, so what arrived since the last -- a hangup -- is
 * delivered with nothing in flight.
 *
 * Result targets are the C layer's: a result of at most FS_CHAN_INLINE_BYTES
 * rides inline in its completion, one of at most FS_SLICE_MAX takes a slice of
 * the channel's result buffer, and a larger one goes to the read buffer, a
 * transfer buffer the client acquires (never maps) and attaches WRITE. Write
 * data rides in the request up to FS_WRITE_INLINE_MAX bytes; more goes through
 * the write buffer, attached READ, or, when that buffer cannot be had, the
 * WRITE carries FS_WRITE_INLINE_MAX bytes and its answer is a short count.
 * Each I/O buffer is sized at its first use, a power of two from FS_IO_MIN to
 * FS_IO_MAX, and grown between calls; one request is in flight at a time, so
 * neither is ever held by another. No request carries a deadline (doc 33, "No
 * deadline on fd I/O"). Everything is allocated once and reused: the runtime
 * never collects.
 */

/* libc's fs channel params and transfer bounds (WASMOS_SYS_FS_*,
 * src/libsys/wasm/include/wasmos/libsys.h). */
const FS_CHAN_SQ_BYTES: u32 = 4096;
const FS_CHAN_CQ_ENTRIES: u32 = 32;
const FS_CHAN_INLINE_BYTES: u32 = 256;
const FS_CHAN_MAX_REQUEST: u32 = 4064;
const FS_CHAN_RESULT_BYTES: u32 = 16384;
const FS_SLICE_MAX: u32 = 4096;
const FS_WRITE_INLINE_MAX: u32 = FS_CHAN_MAX_REQUEST - <u32>FS_WRITE_REQ_BYTES;
const FS_IO_MIN: u32 = 65536;
/** The most one File.read or one WRITE request moves (WASMOS_SYS_FS_IO_MAX). */
export const FS_IO_MAX: i32 = 2097152;
/* The result room a READLINK asks for: the longest target fs-manager resolves
 * (FS_PATH_MAX, as libc's readlink callers size it). */
const FS_PATH_MAX: u32 = 1024;

/* The request record of the call in flight, built here and copied into the
 * channel's op by the submission. */
const FS_RECORD: usize = memory.data(<i32>FS_CHAN_MAX_REQUEST, 8);

/** A message no request claims on the client's endpoint is dropped, so none
 * piles up in the loop's deferred ring; fs-manager's hangup reaches the
 * channel client through its hangup hook first. */
class FsDropUnclaimed extends OnMessage {
    call(msg: IpcMessage): void {}
}

/* The end of the call in flight (a ChanOpCallback): the reply words, and the
 * result -- min(result length, resultMax) bytes -- copied to `dst`, or into a
 * fresh `result` array when dst is 0, from the inline copy, the slice (given
 * back here) or the read buffer. */
class FsCall extends ChanOpCallback {
    done: bool = false;
    status: i32 = 0;
    reply0: i32 = 0;
    reply1: i32 = 0;
    reply2: i32 = 0;
    reply3: i32 = 0;
    resultMax: u32 = 0;
    resultLength: u32 = 0;
    dst: usize = 0;
    result: Uint8Array | null = null;
    /* The result is in the read buffer `readId`. */
    fromRead: bool = false;
    readId: u32 = 0;

    reset(resultMax: u32, dst: usize): void {
        this.done = false;
        this.status = 0;
        this.reply0 = this.reply1 = this.reply2 = this.reply3 = 0;
        this.resultMax = resultMax;
        this.resultLength = 0;
        this.dst = dst;
        this.result = null;
        this.fromRead = false;
        this.readId = 0;
    }

    call(op: ChanOp): void {
        let status = op.status;
        if (status == 0) {
            this.reply0 = <i32>op.reply0;
            this.reply1 = <i32>op.reply1;
            this.reply2 = <i32>op.reply2;
            this.reply3 = <i32>op.reply3;
            let n = op.resultLength;
            if (n > this.resultMax) n = this.resultMax;
            this.resultLength = n;
            if (n != 0) {
                let to = this.dst;
                if (to == 0) {
                    const out = new Uint8Array(<i32>n);
                    this.result = out;
                    to = out.dataStart;
                }
                if (this.fromRead) {
                    if (xfer_buffer_read(<i32>this.readId, <i32>to, <i32>n, 0) != 0) {
                        status = WASMOS_ERR_FS_BUFFER;
                    }
                } else if (op.result != 0) {
                    memory.copy(to, op.result, n);
                }
            }
        }
        const chan = op.chan;
        if (op.holdsSlice && chan !== null) chan.releaseResult(op);
        this.status = status;
        this.done = true;
    }
}

/* The fs channel of one loop. `receiver` is the loop's receiver endpoint at
 * the open: a loop re-initialised over another receiver is a new loop. A link
 * retired from its loop (the loop ended, or its fs-manager endpoint went
 * stale) is closed, its I/O buffers go with the close, and it is dropped once
 * its channel has ended. Each link has a Channel of its own, opened once. */
class FsLink {
    next: FsLink | null = null;
    loop: EventLoop | null = null;
    receiver: i32 = -1;
    endpoint: i32 = -1;
    chan: Channel = new Channel();
    readId: u32 = 0;
    readSize: u32 = 0;
    writeId: u32 = 0;
    writeSize: u32 = 0;
    retired: bool = false;
    onClosed: FsLinkClosed = new FsLinkClosed();

    constructor() {
        this.onClosed.link = this;
    }

    /* Give back both I/O buffers: undo their attachments, and release each
     * once fs-manager's borrow of it is undone (Channel.detachRelease). */
    releaseIo(): void {
        if (this.readId != 0) this.chan.detachRelease(this.readId);
        if (this.writeId != 0) this.chan.detachRelease(this.writeId);
        this.readId = this.readSize = 0;
        this.writeId = this.writeSize = 0;
    }

    /* Make the read (`read`) or write I/O buffer hold at least `n` bytes
     * (n <= FS_IO_MAX), attached with `rights`. A buffer too small is
     * given back first (released once its borrow is undone). 0, or the
     * failing step's code.
     * TODO(#1190): a buffer grown for one large transfer never shrinks, so
     * the link keeps up to FS_IO_MAX bytes lent to fs-manager until its
     * channel ends. */
    ensureIo(read: bool, n: u32, rights: u32): i32 {
        if ((read ? this.readSize : this.writeSize) >= n) return 0;
        let want = FS_IO_MIN;
        while (want < n) want <<= 1;
        const old = read ? this.readId : this.writeId;
        if (old != 0) this.chan.detachRelease(old);
        if (read) this.readId = this.readSize = 0;
        else this.writeId = this.writeSize = 0;
        const bid = xfer_buffer_acquire(<i32>want);
        if (bid < 0) return bid;
        const rc = this.chan.attachBuffer(<u32>bid, want, rights);
        if (rc != 0) {
            xfer_buffer_release(bid);
            return rc;
        }
        if (read) {
            this.readId = <u32>bid;
            this.readSize = want;
        } else {
            this.writeId = <u32>bid;
            this.writeSize = want;
        }
        return 0;
    }
}

/* A retired link's close ended: its I/O buffers go. */
class FsLinkClosed extends ChanStatusCallback {
    link: FsLink | null = null;
    call(status: i32): void {
        (<FsLink>this.link).releaseIo();
    }
}

let g_fsLoop: EventLoop | null = null;
let g_fsLinks: FsLink | null = null;
const g_fsCall = new FsCall();
const g_fsParams = new ChanParams();

/* The loop, set up on first use. null while the endpoint or the loop's select
 * set cannot be created: without the set a wait could not park. */
function fsLoop(): EventLoop | null {
    const replyEndpoint = ensureFsReplyEndpoint();
    if (replyEndpoint < 0) {
        return null;
    }
    let loop = g_fsLoop;
    if (loop !== null && loop.canBlock()) {
        return loop;
    }
    if (loop === null) {
        loop = new EventLoop();
        g_fsLoop = loop;
        g_fsParams.sqBytes = FS_CHAN_SQ_BYTES;
        g_fsParams.cqEntries = FS_CHAN_CQ_ENTRIES;
        g_fsParams.inlineBytes = FS_CHAN_INLINE_BYTES;
        g_fsParams.maxRequest = FS_CHAN_MAX_REQUEST;
        g_fsParams.resultBytes = FS_CHAN_RESULT_BYTES;
    }
    loop.init(replyEndpoint, 1);
    if (!loop.canBlock()) {
        return null;
    }
    loop.setDefault(new FsDropUnclaimed());
    return loop;
}

/* Unlist `l`: its channel is CLOSED and off its client's list. */
function fsLinkUnlist(l: FsLink): void {
    let prev: FsLink | null = null;
    let cur = g_fsLinks;
    while (cur !== null && cur !== l) {
        prev = cur;
        cur = cur.next;
    }
    if (cur === null) return;
    if (prev === null) g_fsLinks = l.next;
    else prev.next = l.next;
    l.next = null;
}

/* Whether `l`'s channel has ended and left its client: it is CLOSED with no
 * request the service may still touch (Channel.idle). */
function fsLinkEnded(l: FsLink): bool {
    return l.chan.state == CHAN_CLOSED && l.chan.idle();
}

/* The fs channel of `loop` to fs-manager at `endpoint`: the loop's live link,
 * or a new one whose open has started (fs_wasm.c, fs_link_for). A link of an
 * earlier loop is retired; one whose channel ended is dropped; one to another
 * endpoint is retired, closed when it is open, and dropped once its channel
 * has ended. A link to this endpoint that is CLOSING, or CLOSED with a request
 * still held, is returned as it is, and fsBegin fails the call with its
 * channel's code: a channel is never opened again in place. Retired links
 * whose channels ended are dropped here too. null with g_fsLastError set to
 * the open's code; an endpoint the
 * kernel no longer has (WASMOS_NOENT) is an fs-manager that ended,
 * WASMOS_PEER_GONE. */
function fsLinkFor(loop: EventLoop, endpoint: i32): FsLink | null {
    let l = g_fsLinks;
    while (l !== null) {
        const next = l.next;
        if (l.retired && fsLinkEnded(l)) {
            l.releaseIo();
            fsLinkUnlist(l);
        }
        l = next;
    }
    l = g_fsLinks;
    while (l !== null && (l.loop !== loop || l.retired)) l = l.next;
    if (l !== null && l.receiver != loop.receiverEndpoint) {
        l.retired = true;
        l.loop = null;
        if (l.chan.state == CHAN_OPEN && l.chan.close(0, l.onClosed) != 0) l.releaseIo();
        l = null;
    }
    if (l !== null && fsLinkEnded(l)) {
        l.releaseIo();
        fsLinkUnlist(l);
        l = null;
    }
    if (l !== null && l.endpoint != endpoint) {
        l.retired = true;
        if (l.chan.state == CHAN_OPEN && l.chan.close(0, l.onClosed) != 0) l.releaseIo();
        l = null;
    }
    if (l !== null) {
        return l;
    }
    l = new FsLink();
    l.loop = loop;
    l.receiver = loop.receiverEndpoint;
    l.endpoint = endpoint;
    const rc = l.chan.open(loop, endpoint, CHAN_PROTOCOL_FS, g_fsParams, 0, null);
    if (rc != 0) {
        g_fsLastError = rc == WASMOS_NOENT ? WASMOS_PEER_GONE : rc;
        return null;
    }
    l.next = g_fsLinks;
    g_fsLinks = l;
    return l;
}

/* Name fs-manager's endpoint and the loop's open fs channel for a call:
 * creating the endpoint and the loop on first use, delivering what arrived
 * since the last call, and waiting for the channel's open. null with
 * g_fsLastError set: WASMOS_ERR_FS_NOT_READY without an fs-manager or a loop,
 * or the code the channel's open or the channel ended with. */
function fsBegin(): FsLink | null {
    const endpoint = fs_endpoint();
    if (endpoint < 0) {
        g_fsLastError = WASMOS_ERR_FS_NOT_READY;
        return null;
    }
    const loop = fsLoop();
    if (loop === null) {
        g_fsLastError = WASMOS_ERR_FS_NOT_READY;
        return null;
    }
    while (loop.drain(8) > 0) {}
    const link = fsLinkFor(loop, endpoint);
    if (link === null) return null;
    while (link.chan.state == CHAN_OPENING) loop.poll(1);
    if (link.chan.state != CHAN_OPEN) {
        const status = link.chan.status;
        g_fsLastError = status < 0 ? status : WASMOS_ERR_CHAN_CLOSED;
        return null;
    }
    return link;
}

/* Wait for the call in flight to end, after a submission that returned `rc`.
 * Returns 0 with the reply in g_fsCall, or the packed code; g_fsLastError
 * holds the outcome either way. */
function fsWait(link: FsLink, rc: i32): i32 {
    if (rc == 0) {
        const loop = <EventLoop>link.loop;
        while (!g_fsCall.done) loop.poll(1);
        rc = g_fsCall.status;
    }
    g_fsLastError = rc;
    return rc;
}

/* One request: `opcode` with the FS_RECORD bytes [0, length), its result of
 * at most `resultMax` bytes (a READ's count) to `dst` or, with dst 0, into
 * g_fsCall.result. Returns 0 with the reply in g_fsCall, or the packed code
 * (in g_fsLastError too): the completion's, WASMOS_PEER_GONE, the channel's
 * open's, WASMOS_ERR_FS_NOT_READY, or the read buffer's acquire or attach (a
 * READ or READDIR then asks for at most FS_SLICE_MAX bytes instead). */
function fsCall(opcode: u32, length: u32, resultMax: u32, dst: usize): i32 {
    const link = fsBegin();
    if (link === null) return g_fsLastError;
    g_fsCall.reset(resultMax, dst);
    let rc: i32;
    if (resultMax <= FS_SLICE_MAX) {
        rc = link.chan.submit(opcode, FS_RECORD, length, resultMax, 0, 0, g_fsCall);
    } else {
        const n = resultMax < <u32>FS_IO_MAX ? resultMax : <u32>FS_IO_MAX;
        rc = link.ensureIo(true, n, CHAN_WRITE);
        if (rc != 0 && (opcode == <u32>FS_IPC_READ_REQ || opcode == <u32>FS_IPC_READDIR_REQ)) {
            /* No read buffer to be had: a READ or READDIR asks for what a
             * slice holds, and its short count is followed up. */
            g_fsCall.resultMax = FS_SLICE_MAX;
            rc = link.chan.submit(opcode, FS_RECORD, length, FS_SLICE_MAX, 0, 0, g_fsCall);
        } else if (rc == 0) {
            g_fsCall.fromRead = true;
            g_fsCall.readId = link.readId;
            g_fsCall.resultMax = n;
            rc = link.chan.submitTo(
                opcode,
                FS_RECORD,
                length,
                link.readId,
                0,
                n,
                CHAN_WRITE,
                0,
                0,
                g_fsCall,
            );
        }
    }
    return fsWait(link, rc);
}

/* One WRITE of up to FS_IO_MAX bytes of `src`: in the request up to
 * FS_WRITE_INLINE_MAX, else through the write buffer -- or, when that cannot
 * be had, FS_WRITE_INLINE_MAX bytes in the request. Returns as fsCall, with
 * WASMOS_ERR_FS_BUFFER when the copy into the write buffer fails. */
function fsWrite(fd: i32, src: usize, len: u32): i32 {
    const link = fsBegin();
    if (link === null) return g_fsLastError;
    g_fsCall.reset(0, 0);
    let n = len < <u32>FS_IO_MAX ? len : <u32>FS_IO_MAX;
    if (n > FS_WRITE_INLINE_MAX && link.ensureIo(false, n, CHAN_READ) != 0) {
        n = FS_WRITE_INLINE_MAX;
    }
    const w = changetype<FsWriteReq>(FS_RECORD);
    w.fd = <u32>fd;
    w.length = n;
    let rc: i32;
    if (n <= FS_WRITE_INLINE_MAX) {
        w.dataBufferId = 0;
        w.dataOffset = 0;
        if (n != 0) memory.copy(FS_RECORD + <usize>FS_WRITE_REQ_BYTES, src, n);
        rc = link.chan.submit(
            <u32>FS_IPC_WRITE_REQ,
            FS_RECORD,
            <u32>FS_WRITE_REQ_BYTES + n,
            0,
            0,
            0,
            g_fsCall,
        );
    } else {
        if (xfer_buffer_write(<i32>link.writeId, <i32>src, <i32>n, 0) != 0) {
            g_fsLastError = WASMOS_ERR_FS_BUFFER;
            return WASMOS_ERR_FS_BUFFER;
        }
        w.dataBufferId = link.writeId;
        w.dataOffset = 0;
        rc = link.chan.submitTo(
            <u32>FS_IPC_WRITE_REQ,
            FS_RECORD,
            <u32>FS_WRITE_REQ_BYTES,
            link.writeId,
            0,
            n,
            CHAN_READ,
            0,
            0,
            g_fsCall,
        );
    }
    return fsWait(link, rc);
}

/* Build a path request in FS_RECORD: a wasmos_fs_path_req_t with `flags`,
 * the path's UTF-8 bytes, and, with `second` (SYMLINK's target), a NUL and
 * its bytes. Returns the record's length, or WASMOS_ERR_FS_BAD_ARGS for an
 * empty path or second, or WASMOS_ERR_FS_PATH_TOO_LONG for paths the request
 * cannot carry; g_fsLastError holds the code. */
function fsPathRecord(path: string, flags: i32, second: string | null): i32 {
    const len = <u32>String.UTF8.byteLength(path);
    const secondLen = second !== null ? <u32>String.UTF8.byteLength(second) : 0;
    if (len == 0 || (second !== null && secondLen == 0)) {
        g_fsLastError = WASMOS_ERR_FS_BAD_ARGS;
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    const total = <u64>FS_PATH_REQ_BYTES + len + (second !== null ? 1 + <u64>secondLen : 0);
    if (total > <u64>FS_CHAN_MAX_REQUEST) {
        g_fsLastError = WASMOS_ERR_FS_PATH_TOO_LONG;
        return WASMOS_ERR_FS_PATH_TOO_LONG;
    }
    const p = changetype<FsPathReq>(FS_RECORD);
    p.pathLen = len;
    p.flags = <u32>flags;
    p.secondLen = secondLen;
    p.openerContext = 0;
    const at = FS_RECORD + <usize>FS_PATH_REQ_BYTES;
    String.UTF8.encodeUnsafe(changetype<usize>(path), path.length, at);
    if (second !== null) {
        store<u8>(at + len, 0);
        String.UTF8.encodeUnsafe(changetype<usize>(second), second.length, at + len + 1);
    }
    return <i32>total;
}

/* Build an fd request (READ, SEEK, CLOSE) in FS_RECORD. */
function fsFdRecord(fd: i32, arg1: i32, arg2: i32): u32 {
    const f = changetype<FsFdReq>(FS_RECORD);
    f.fd = <u32>fd;
    f.arg1 = <u32>arg1;
    f.arg2 = <u32>arg2;
    f.reserved = 0;
    return <u32>FS_FD_REQ_BYTES;
}

/* A path request with no result. 0 with the reply in g_fsCall, or the code. */
function fsPathCall(opcode: i32, path: string, flags: i32, second: string | null): i32 {
    const length = fsPathRecord(path, flags, second);
    if (length < 0) return length;
    return fsCall(<u32>opcode, <u32>length, 0, 0);
}

/**
 * Comparisons for secrets, the AssemblyScript counterparts of libc's
 * timingsafe_bcmp and timingsafe_memcmp (string.h), which an AssemblyScript
 * module does not link: every byte of both ranges is read, with no
 * data-dependent branch in this code or in WARP's; timing is best effort,
 * which neither the JIT nor the CPU promises.
 */
export namespace timingsafe {
    /** 0 when the `count` bytes at `a` and `b` are equal, else 1. */
    export function bcmp(a: usize, b: usize, count: usize): i32 {
        let diff: u32 = 0;
        for (let i: usize = 0; i < count; i++) {
            diff |= <u32>(load<u8>(a + i) ^ load<u8>(b + i));
        }
        return <i32>((diff + 0xff) >> 8);
    }

    /** -1, 0 or 1 as the first differing byte, compared unsigned, orders them. */
    export function memcmp(a: usize, b: usize, count: usize): i32 {
        let result: i32 = 0;
        let done: i32 = 0;
        for (let i: usize = 0; i < count; i++) {
            const x = <i32>load<u8>(a + i);
            const y = <i32>load<u8>(b + i);
            const lt = (x - y) >> 8;
            const gt = (y - x) >> 8;
            result |= (lt - gt) & ~done;
            done |= lt | gt;
        }
        return result;
    }
}

/**
 * Console output and line input. Everything here goes to the process's console
 * (the kernel log / its terminal), not to a file descriptor, and every write
 * returns true on success and false when the console host call refused it.
 */
export namespace std {
    /** Writes `text` as UTF-8 with no trailing newline and no NUL. */
    export function write(text: string): bool {
        return writeStringRaw(text);
    }

    /** Identical to `write`: no newline is appended, unlike C's puts. */
    export function puts(text: string): bool {
        return writeStringRaw(text);
    }

    /**
     * Writes `text` verbatim: this port does no formatting and takes no format
     * arguments. The name is kept for parity with the other language ports;
     * build the string with AssemblyScript's own concatenation.
     */
    export function printf(text: string): bool {
        return writeStringRaw(text);
    }

    /** Writes `text` followed by a newline. */
    export function println(text: string): bool {
        return writeStringRaw(text + "\n");
    }

    /**
     * Reads console bytes up to and including the first newline and returns them
     * decoded as UTF-8, or null when `maxLen` is under 2 or a read failed.
     *
     * The newline, when one arrived, is part of the result. Reads stop as soon
     * as the console has no byte ready, so a short line is normal and does not
     * mean end of input; this does not park until a full line exists. `maxLen`
     * is the scratch capacity, capped at 1024, and the whole scratch buffer is
     * decoded -- so the result carries the NUL terminator and the unused
     * capacity as trailing U+0000 characters.
     */
    export function readline(maxLen: i32 = 128): string | null {
        if (maxLen <= 1) {
            return null;
        }
        const limit = maxLen > 1024 ? 1024 : maxLen;
        const out = new Uint8Array(limit);
        let pos: i32 = 0;
        while (pos + 1 < limit) {
            const got = console_read((out.dataStart as i32) + pos, 1);
            if (got < 0) {
                return null;
            }
            if (got == 0) {
                break;
            }
            if (out[pos] == 10) {
                pos += 1;
                break;
            }
            pos += 1;
        }
        out[pos] = 0;
        return String.UTF8.decode(out.buffer, false);
    }
}


@external("wasmos", "io_in8") declare function io_in8_raw(port: i32, out: i32): i32;


@external("wasmos", "io_in16") declare function io_in16_raw(port: i32, out: i32): i32;


@external("wasmos", "io_region_in8")
declare function io_region_in8_raw(region: i32, offset: i32, out: i32): i32;


@external("wasmos", "io_region_in32")
declare function io_region_in32_raw(region: i32, offset: i32, out: i32): i32;

/* The port-read host calls report the value through an out-parameter and the
 * outcome through the return, so a refused read is distinguishable from the
 * all-ones an absent device reads back. One scratch cell and one status check
 * live here rather than in every driver.
 *
 * The wrappers fold both back into an i32, which is safe where the host call
 * was not: a byte and a word cannot reach the negative range, so a negative
 * result here is unambiguously the WASMOS_ERR_IO_* code. Callers must test
 * `< 0` -- masking the result throws the distinction away again. */
const g_ioScratch = new Uint8Array(4);

export namespace io {
    /** Reads a byte: 0..255, or a negative WASMOS_ERR_IO_* code. */
    export function in8(port: i32): i32 {
        const ptr = g_ioScratch.dataStart;
        const rc = io_in8_raw(port, ptr as i32);
        return rc != 0 ? rc : <i32>load<u8>(ptr);
    }

    /** Reads a word: 0..65535, or a negative WASMOS_ERR_IO_* code. */
    export function in16(port: i32): i32 {
        const ptr = g_ioScratch.dataStart;
        const rc = io_in16_raw(port, ptr as i32);
        return rc != 0 ? rc : <i32>load<u16>(ptr);
    }

    /** Reads a byte at `offset` in granted register window `region`
     *  (io_region_in8): 0..255, or a negative WASMOS_ERR_IO_* code. */
    export function regionIn8(region: i32, offset: i32): i32 {
        const ptr = g_ioScratch.dataStart;
        const rc = io_region_in8_raw(region, offset, ptr as i32);
        return rc != 0 ? rc : <i32>load<u8>(ptr);
    }

    /** Reads a 32-bit register at `offset` in granted register window `region`
     *  (io_region_in32): 0..0xFFFFFFFF, or a negative WASMOS_ERR_IO_* code. An
     *  i64 because a register can read all ones, which as an i32 would be a
     *  failure code. */
    export function regionIn32(region: i32, offset: i32): i64 {
        const ptr = g_ioScratch.dataStart;
        const rc = io_region_in32_raw(region, offset, ptr as i32);
        return rc != 0 ? <i64>rc : <i64>load<u32>(ptr);
    }
}

/**
 * An open file, wrapping the FS manager's client-side descriptor. Instances come
 * from the fs.open* helpers; the constructor takes a descriptor the caller
 * already owns.
 */
export class File {
    constructor(private fd: i32) {}

    /**
     * Reads at the file's current offset and returns a freshly allocated array
     * of exactly the bytes read: an empty array at end of file, or null on any
     * failure, with fsLastError() naming its code (WASMOS_ERR_FS_BACKEND_IPC
     * for a count above what was asked for or delivered).
     *
     * One request per call, so a short array is normal and is not the end of
     * the file: the request asks for at most FS_SLICE_MAX bytes when the read
     * buffer cannot be had, and a stream returns what it has. Only an empty
     * array is the end. `maxLen` bounds the request; 0 or a value above
     * FS_IO_MAX means FS_IO_MAX. The whole file is read by fs.readFile, which
     * loops over this until an empty array.
     */
    read(maxLen: i32 = 0): Uint8Array | null {
        let requested = maxLen;
        if (requested <= 0 || requested > FS_IO_MAX) {
            requested = FS_IO_MAX;
        }
        const length = fsFdRecord(this.fd, 0, 0);
        if (fsCall(<u32>FS_IPC_READ_REQ, length, <u32>requested, 0) != 0) {
            return null;
        }
        const count = g_fsCall.reply0;
        const result = g_fsCall.result;
        const have = result !== null ? result.length : 0;
        if (count < 0 || count > requested || count > have) {
            g_fsLastError = WASMOS_ERR_FS_BACKEND_IPC;
            return null;
        }
        if (count == 0) {
            return new Uint8Array(0);
        }
        const bytes = <Uint8Array>result;
        return count == have ? bytes : bytes.subarray(0, count);
    }

    /**
     * Releases the descriptor at the FS manager. True only when the manager
     * reported success; the descriptor is not cleared here, so closing twice
     * sends a second request.
     */
    close(): bool {
        const length = fsFdRecord(this.fd, 0, 0);
        return fsCall(<u32>FS_IPC_CLOSE_REQ, length, 0, 0) == 0 && g_fsCall.reply0 == 0;
    }

    /**
     * Writes `buffer` at the file's current offset and returns how many bytes
     * the FS manager accepted, or, when nothing at all could be written, the
     * negative packed code (abi/errors.yaml) of what stopped it, as
     * fsLastError() reports it: the one the filesystem's completion carried,
     * WASMOS_PEER_GONE, WASMOS_ERR_FS_NOT_READY, WASMOS_ERR_FS_BUFFER for a
     * failed copy into the write buffer, or WASMOS_ERR_FS_BACKEND_IPC for a
     * count that is negative or above what the request carried.
     *
     * As libc's write(): each request moves at most FS_IO_MAX bytes, and the
     * loop goes on after a short count until everything went out, a request
     * accepted nothing, or one failed. A failure after some bytes went out
     * reports those bytes rather than the error.
     */
    write(buffer: Uint8Array): i32 {
        let done = 0;
        // 0, or the negative code that ended the loop early.
        let failure = 0;
        while (done < buffer.length) {
            let chunk = buffer.length - done;
            if (chunk > FS_IO_MAX) {
                chunk = FS_IO_MAX;
            }
            failure = fsWrite(this.fd, buffer.dataStart + <usize>done, <u32>chunk);
            const accepted = g_fsCall.reply0;
            if (failure == 0 && (accepted < 0 || accepted > chunk)) {
                failure = WASMOS_ERR_FS_BACKEND_IPC;
                g_fsLastError = failure;
            }
            if (failure != 0 || accepted == 0) {
                break;
            }
            done += accepted;
        }
        if (failure != 0 && done == 0) {
            return failure;
        }
        return done;
    }

    /**
     * Moves the file offset to `offset` bytes from the SEEK_SET / SEEK_CUR /
     * SEEK_END origin and returns the new absolute offset, or the negative
     * packed code (abi/errors.yaml) the request failed with, as fsLastError()
     * reports it: the one the filesystem's completion carried,
     * WASMOS_PEER_GONE, or WASMOS_ERR_FS_NOT_READY. A negative offset in the
     * filesystem's answer is passed on as it is. A target outside [0, size] is
     * refused by the backend; seeking past the end does not extend the file.
     */
    seek(offset: i32, whence: i32): i32 {
        const length = fsFdRecord(this.fd, offset, whence);
        const rc = fsCall(<u32>FS_IPC_SEEK_REQ, length, 0, 0);
        if (rc != 0) {
            return rc;
        }
        return g_fsCall.reply0;
    }
}

/**
 * Synchronous message passing. `call` and `recv` park the process in the kernel
 * until a message arrives; a component that must keep serving its own endpoint
 * while a request is outstanding uses the EventLoop in eventloop.ts instead.
 */
/* abi/opcodes.yaml system band: spelled out because the AS libc stage holds no
 * generated opcode file. */
const WASMOS_IPC_HANGUP: i32 = 0xff03;

export namespace ipc {
    let lastCallPeerGone: bool = false;
    let lastRecvError: i32 = 0;

    /** True when the last call() ended because its server was gone. */
    export function peerGone(): bool {
        return lastCallPeerGone;
    }

    /**
     * 0 when the last receive -- by recv(), tryRecv() or a call() that got as
     * far as waiting for its reply -- received or found its queue empty;
     * otherwise the packed code the kernel refused it with, unchanged
     * (abi/hostcalls.yaml ipc_recv_messages): WASMOS_NOENT for an endpoint that
     * does not exist, WASMOS_DENIED for one the caller does not own, and so on.
     */
    export function recvError(): i32 {
        return lastRecvError;
    }

    /**
     * A received message. The four argument words are protocol-defined; `source`
     * is the endpoint to address a reply to, `destination` the endpoint it
     * arrived on.
     */
    export class Reply {
        constructor(
            public type: i32 = 0,
            public requestId: i32 = 0,
            public source: i32 = 0,
            public destination: i32 = 0,
            public arg0: i32 = 0,
            public arg1: i32 = 0,
            public arg2: i32 = 0,
            public arg3: i32 = 0,
        ) {}
    }

    /* The message the last receive wrote, as a Reply. */
    function scratchReply(): Reply {
        return new Reply(
            ipcScratch(IPC_MSG_TYPE),
            ipcScratch(IPC_MSG_REQUEST_ID),
            ipcScratch(IPC_MSG_SOURCE),
            ipcScratch(IPC_MSG_DESTINATION),
            ipcScratch(IPC_MSG_ARG0),
            ipcScratch(IPC_MSG_ARG1),
            ipcScratch(IPC_MSG_ARG2),
            ipcScratch(IPC_MSG_ARG3),
        );
    }

    /* Receive one message into the scratch, blocking or not, in one host call.
     * True when one arrived; false with lastRecvError 0 for an empty queue, or
     * the refusal's code. */
    function receive(endpoint: i32, block: bool): bool {
        const n = block
            ? ipc_recv_messages(endpoint, IPC_RECV_SCRATCH, IPC_MESSAGE_BYTES)
            : ipc_try_recv_messages(endpoint, IPC_RECV_SCRATCH, IPC_MESSAGE_BYTES);
        lastRecvError = n < 0 ? n : 0;
        return n > 0;
    }

    // Create a new message endpoint (for servers setting up their receive endpoint).
    export function createEndpoint(): i32 {
        return ipc_create_endpoint();
    }

    // Send a request to server and block until the reply carrying this call's
    // request id arrives on the per-context managed reply endpoint. Anything
    // else that lands there meanwhile is consumed and DISCARDED; a component
    // that must not lose those messages uses the EventLoop in eventloop.ts.
    // An await is registered first (ipc_peer_await), so a server that has no
    // owner, or ends before it answers, ends the call with null and peerGone()
    // true instead of leaving it waiting.
    export function call(
        server: i32,
        type: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ): Reply | null {
        const replyEndpoint = ensureIpcReplyEndpoint();
        if (server < 0 || replyEndpoint < 0) {
            return null;
        }
        const requestId = nextIpcRequestId();
        lastCallPeerGone = false;
        if (ipc_peer_await(replyEndpoint, server) == WASMOS_NOENT) {
            lastCallPeerGone = true;
            return null;
        }
        if (ipc_send(server, replyEndpoint, type, requestId, arg0, arg1, arg2, arg3) != 0) {
            return null;
        }
        while (true) {
            if (!receive(replyEndpoint, true)) {
                return null;
            }
            if (
                ipcScratch(IPC_MSG_TYPE) == WASMOS_IPC_HANGUP &&
                ipcScratch(IPC_MSG_ARG0) == server
            ) {
                lastCallPeerGone = true;
                return null;
            }
            // TODO: also require the source to be server, as wasmos_ipc_call
            // and the Go, Rust and Zig bindings do; without it a message
            // carrying this request id from another endpoint is accepted as
            // the reply.
            if (ipcScratch(IPC_MSG_REQUEST_ID) != requestId) {
                continue;
            }
            return scratchReply();
        }
    }

    // Block until a message arrives on endpoint (for servers).
    // Parks the process indefinitely: no timeout, no interruption. Every message
    // queued on the endpoint is returned, replies and requests alike, so a
    // server that also issues requests must demultiplex on requestId itself.
    // Null for a negative endpoint or a receive error, whose code recvError()
    // reports. The message arrives whole, in one host call.
    export function recv(endpoint: i32): Reply | null {
        if (endpoint < 0) {
            lastRecvError = WASMOS_INVAL;
            return null;
        }
        return receive(endpoint, true) ? scratchReply() : null;
    }

    // Take the next message queued on endpoint without blocking. Null when the
    // queue is empty (recvError() 0) or the receive was refused (recvError()
    // the code).
    export function tryRecv(endpoint: i32): Reply | null {
        if (endpoint < 0) {
            lastRecvError = WASMOS_INVAL;
            return null;
        }
        return receive(endpoint, false) ? scratchReply() : null;
    }

    // Send a reply from a server back to the caller's private reply endpoint.
    // source should be the server's own service endpoint.
    // destination should be req.source from the incoming request.
    // requestId must be echoed from the request or the caller cannot match the
    // reply. True once the message is queued -- not once the peer has read it;
    // false means the send itself was refused.
    export function reply(
        destination: i32,
        source: i32,
        type: i32,
        requestId: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ): bool {
        return ipc_send(destination, source, type, requestId, arg0, arg1, arg2, arg3) == 0;
    }
}

/**
 * Synchronous filesystem access on the client's fs channel to the FS manager
 * (the filesystem client above): every call submits one request and waits
 * for its completion.
 *
 * Failures collapse to null / false; fsLastError() names the packed code of
 * the last failure -- the filesystem's (WASMOS_ERR_FS_NOT_FOUND,
 * WASMOS_ERR_FS_BUSY, ...), WASMOS_PEER_GONE, WASMOS_ERR_FS_NOT_READY, or
 * WASMOS_ERR_FS_BAD_ARGS / WASMOS_ERR_FS_PATH_TOO_LONG for a path the request
 * cannot carry. Nothing is retried: every code is final.
 */
export namespace fs {
    function openWithFlags(path: string, flags: i32): File | null {
        if (fsPathCall(FS_IPC_OPEN_REQ, path, flags, null) != 0 || g_fsCall.reply0 < 0) {
            return null;
        }
        return new File(g_fsCall.reply0);
    }

    /**
     * Opens an existing file for reading. Null when the path is missing, does
     * not fit a request, or the open was refused.
     */
    export function openRead(path: string): File | null {
        return openWithFlags(path, O_RDONLY);
    }

    /**
     * Opens an existing file for writing at offset 0 without truncating it.
     * Does not create the file.
     */
    export function openWrite(path: string): File | null {
        return openWithFlags(path, O_WRONLY);
    }

    /** Opens for writing, creating the file if needed and truncating it. */
    export function create(path: string): File | null {
        return openWithFlags(path, O_WRONLY | O_CREAT | O_TRUNC);
    }

    /** Opens for writing, creating the file if needed and appending to it. */
    export function openAppend(path: string): File | null {
        return openWithFlags(path, O_WRONLY | O_CREAT | O_APPEND);
    }

    /**
     * Returns the size and file-type bits of `path` without opening it,
     * following a link at any component, or null when it does not exist.
     */
    export function stat(path: string): FileStat | null {
        return statFlags(path, 0);
    }

    /**
     * `stat` that reports a symbolic link named by the last component itself:
     * mode S_IFLNK, size the target's length.
     */
    export function lstat(path: string): FileStat | null {
        return statFlags(path, FS_PATH_NOFOLLOW);
    }

    function statFlags(path: string, flags: i32): FileStat | null {
        if (fsPathCall(FS_IPC_STAT_REQ, path, flags, null) != 0 || g_fsCall.reply0 < 0) {
            return null;
        }
        return new FileStat(g_fsCall.reply0, g_fsCall.reply1 & S_IFMT);
    }

    /**
     * Creates a symbolic link at `linkPath` holding `target` verbatim. The
     * target need not exist. False when either string is empty or the two do
     * not fit a request, an entry exists at `linkPath`, or the filesystem has
     * no links (FAT).
     */
    export function symlink(target: string, linkPath: string): bool {
        return fsPathCall(FS_IPC_SYMLINK_REQ, linkPath, 0, target) == 0 && g_fsCall.reply0 == 0;
    }

    /**
     * Returns the target of the symbolic link `path`, at most FS_PATH_MAX
     * bytes, or null when the request failed or the last component is not a
     * link.
     */
    export function readLink(path: string): string | null {
        const length = fsPathRecord(path, 0, null);
        if (length < 0 || fsCall(<u32>FS_IPC_READLINK_REQ, <u32>length, FS_PATH_MAX, 0) != 0) {
            return null;
        }
        const n = g_fsCall.reply0;
        const result = g_fsCall.result;
        if (n <= 0 || result === null || n > result.length) {
            if (n > 0) g_fsLastError = WASMOS_ERR_FS_BACKEND_IPC;
            return null;
        }
        return String.UTF8.decodeUnsafe(result.dataStart, n, false);
    }

    /** Removes a file. False when the path is unusable or the backend refused it. */
    export function unlink(path: string): bool {
        return fsPathCall(FS_IPC_UNLINK_REQ, path, 0, null) == 0 && g_fsCall.reply0 == 0;
    }

    /** Creates a directory. False when the path is unusable or the backend refused it. */
    export function mkdir(path: string): bool {
        return fsPathCall(FS_IPC_MKDIR_REQ, path, 0, null) == 0 && g_fsCall.reply0 == 0;
    }

    /** Removes a directory. False when the path is unusable or the backend refused it. */
    export function rmdir(path: string): bool {
        return fsPathCall(FS_IPC_RMDIR_REQ, path, 0, null) == 0 && g_fsCall.reply0 == 0;
    }

    /**
     * Lists the current directory as text -- one line per entry, a directory's
     * with a trailing '/' and a symbolic link's with a trailing "/@" -- or null
     * on failure.
     *
     * The listing is fetched by READDIR requests from a cursor, each asking
     * for the room left of `maxLen` bytes (at most FS_IO_MAX); fs-manager
     * answers whole entries only. A listing that does not fit ends at the last
     * whole entry that does: the chunk whose room takes not even the next
     * entry is refused WASMOS_ERR_FS_SPAN_TOO_SMALL, which ends a listing
     * that holds entries and fails (null) one that holds none.
     */
    export function readDir(maxLen: i32 = 512): string | null {
        if (maxLen <= 1) {
            return null;
        }
        const out = new Uint8Array(maxLen);
        let done: i32 = 0;
        let cursor: u32 = 0;
        while (true) {
            let room = maxLen - done;
            if (room > FS_IO_MAX) {
                room = FS_IO_MAX;
            }
            const req = changetype<FsReaddirReq>(FS_RECORD);
            req.cursor = cursor;
            req.pathLen = 0;
            if (
                fsCall(
                    <u32>FS_IPC_READDIR_REQ,
                    <u32>FS_READDIR_REQ_BYTES,
                    <u32>room,
                    out.dataStart + <usize>done,
                ) != 0
            ) {
                if (g_fsLastError == WASMOS_ERR_FS_SPAN_TOO_SMALL && done > 0) {
                    break;
                }
                return null;
            }
            const bytes = g_fsCall.reply1;
            if (bytes < 0 || bytes > room || <u32>bytes > g_fsCall.resultLength) {
                g_fsLastError = WASMOS_ERR_FS_BACKEND_IPC;
                return null;
            }
            done += bytes;
            if (g_fsCall.reply3 == 0 || bytes == 0 || done == maxLen) {
                break;
            }
            cursor = <u32>g_fsCall.reply3;
        }
        return String.UTF8.decodeUnsafe(out.dataStart, done, false);
    }

    /**
     * Opens `path`, reads it to the end and returns the whole contents, or null
     * when the open or any read failed (the file is closed either way).
     *
     * Chunks are accumulated and then copied into one array, so the file is held
     * twice in memory at the end of the call. The loop reads until a read
     * returns no byte: a shorter chunk is not the end, since a read asks for
     * at most a slice when the read buffer cannot be had.
     */
    export function readFile(path: string): Uint8Array | null {
        const file = openRead(path);
        if (file == null) {
            return null;
        }

        const chunks = new Array<Uint8Array>();
        let total = 0;
        while (true) {
            const chunk = file.read();
            if (chunk == null) {
                file.close();
                return null;
            }
            if (chunk.length == 0) {
                break;
            }
            chunks.push(chunk);
            total += chunk.length;
        }
        file.close();

        const output = new Uint8Array(total);
        let offset = 0;
        for (let i = 0; i < chunks.length; ++i) {
            const chunk = chunks[i];
            memory.copy(output.dataStart + offset, chunk.dataStart, chunk.length);
            offset += chunk.length;
        }
        return output;
    }

    /**
     * `readFile` decoded as UTF-8, without treating a NUL as a terminator: a
     * binary file comes back as a string with embedded U+0000 characters.
     */
    export function readTextFile(path: string): string | null {
        const bytes = readFile(path);
        if (bytes == null) {
            return null;
        }
        return String.UTF8.decodeUnsafe(bytes.dataStart, bytes.length, false);
    }
}
