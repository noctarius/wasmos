import {
    WASMOS_ERR_FS_BACKEND_IPC,
    WASMOS_ERR_FS_BUFFER,
    WASMOS_ERR_FS_CLIENT_INFLIGHT,
    WASMOS_ERR_FS_NOT_READY,
    WASMOS_FULL,
    WASMOS_INVAL,
    WASMOS_NOENT,
    WASMOS_PEER_GONE,
} from "./wasmos_status";
import {FutureState} from "./coroutine";
import {EventLoop, IpcFuture, IpcMessage, OnMessage, ReplyStatus} from "./eventloop";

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
const FS_IPC_RESP: i32 = 0x480;
const FS_IPC_ERROR: i32 = 0x4ff;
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


@external("wasmos", "xfer_buffer_size") declare function xfer_buffer_size(): i32;
// Object/owner/borrow xfer ABI (owner-push): read/write name the object by
// buffer_id. acquire creates an owned buffer; borrow grants a named endpoint's
// context rights over it; release destroys it. See src/libc/src/unistd.c.
@external("wasmos", "xfer_buffer_write")
declare function xfer_buffer_write(bufferId: i32, ptr: i32, len: i32, offset: i32): i32;


@external("wasmos", "xfer_buffer_read")
declare function xfer_buffer_read(bufferId: i32, ptr: i32, len: i32, offset: i32): i32;


@external("wasmos", "xfer_buffer_acquire")
declare function xfer_buffer_acquire(minimumSize: i32): i32;


@external("wasmos", "xfer_buffer_borrow")
declare function xfer_buffer_borrow(granteeEndpoint: i32, bufferId: i32, flags: i32): i32;


@external("wasmos", "xfer_buffer_release") declare function xfer_buffer_release(bufferId: i32): i32;
// GRANT flags mirror WASMOS_BUFFER_GRANT_READ|WRITE.
const XFER_GRANT_RW: i32 = 0x3;


@external("wasmos", "spawn_info_buffer") declare function spawn_info_buffer(): i32;


@external("wasmos", "thread_gettid") declare function thread_gettid(): i32;


@external("wasmos", "thread_yield") declare function thread_yield(): i32;


@external("wasmos", "mutex_try_lock") declare function mutex_try_lock(ptr: i32): i32;


@external("wasmos", "mutex_unlock") declare function mutex_unlock(ptr: i32): i32;

let g_fsReplyEndpoint: i32 = -1;
/* The outcome of the last FS request (fsLastError): 0 or a packed code. */
let g_fsLastError: i32 = 0;

/**
 * How many WASMOS_ERR_FS_CLIENT_INFLIGHT answers one FS request takes before it
 * reports CLIENT_INFLIGHT, as the C binding does
 * (WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT, src/libsys/wasm/include/wasmos/libsys.h).
 */
const FS_INFLIGHT_RETRY_LIMIT: i32 = 256;
/**
 * How many sends of one FS request find fs-manager's queue full before the
 * request fails, as the C binding does (WASMOS_SYS_FS_SEND_RETRY_LIMIT).
 */
const FS_SEND_RETRY_LIMIT: i32 = 4096;

/**
 * The outcome of the last FS request, as C's libc_fs_exchange reports it: 0
 * after a request that succeeded, else the negative packed code
 * (abi/errors.yaml, generated in wasmos_status.ts) it failed with -- the code
 * the filesystem's error reply carried, such as WASMOS_ERR_FS_NOT_FOUND,
 * WASMOS_ERR_FS_NOT_READY when no FS service is registered, WASMOS_PEER_GONE
 * when fs-manager has ended or ends before it answers, or
 * WASMOS_ERR_FS_BACKEND_IPC when the exchange itself failed. A failure before
 * any request is attempted (an empty path, no transfer buffer) leaves it alone.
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

class FsResponse {
    constructor(
        public arg0: i32 = 0,
        public arg1: i32 = 0,
        public arg2: i32 = 0,
        public arg3: i32 = 0,
    ) {}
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
 * libc file calls (src/libc/src/unistd.c; docs/architecture/14-libsys-and-
 * service-runtime.md, "libc File Calls"): an endpoint of its own, an
 * EventLoop over it, and the one request in flight as an IpcFuture. A call
 * waits for its answer by polling that loop, which parks on the loop's select
 * set; the caller's own endpoints are never received from. The endpoint is the
 * binding's alone, so its loop receives only fs-manager's answers -- an answer
 * carrying another request's id is a leftover of a call that already returned
 * and is dropped -- and the kernel's hangup of fs-manager, which rejects the
 * request in flight with WASMOS_PEER_GONE. Everything is allocated once, on
 * the first request: the runtime never collects.
 */

/** The FS reply rule: FS_IPC_RESP resolves; an FS_IPC_ERROR rejects with the
 * packed code it carries (CLIENT_INFLIGHT included, retried by fsRequest);
 * anything else is WASMOS_ERR_FS_BACKEND_IPC. */
class FsReplyStatus extends ReplyStatus {
    call(reply: IpcMessage): i32 {
        if (reply.type == FS_IPC_RESP) return 0;
        if (reply.type != FS_IPC_ERROR || reply.arg0 >= 0) return WASMOS_ERR_FS_BACKEND_IPC;
        return reply.arg0;
    }
}

/** fs-manager ended (arg0 names its endpoint): the request in flight cannot be
 * answered. A hangup between requests finds nothing in flight. */
class FsOnHangup extends OnMessage {
    call(msg: IpcMessage): void {
        const request = g_fsRequest;
        if (g_fsInFlight && request !== null && msg.arg0 == g_fsAwaited) {
            request.cancel(WASMOS_PEER_GONE);
        }
    }
}

/** A message no request claims -- a leftover answer -- is dropped, so none
 * piles up in the loop's deferred ring. */
class FsDropUnclaimed extends OnMessage {
    call(msg: IpcMessage): void {}
}

let g_fsLoop: EventLoop | null = null;
let g_fsRequest: IpcFuture | null = null;
let g_fsInFlight: bool = false;
/* The fs-manager endpoint the request in flight went to. */
let g_fsAwaited: i32 = -1;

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
        g_fsRequest = new IpcFuture(new FsReplyStatus());
    }
    loop.init(replyEndpoint, 1);
    if (!loop.canBlock()) {
        return null;
    }
    loop.setDefault(new FsDropUnclaimed());
    loop.register(WASMOS_IPC_HANGUP, new FsOnHangup());
    return loop;
}

/*
 * Send one FS request and wait for its FS_IPC_RESP. A
 * WASMOS_ERR_FS_CLIENT_INFLIGHT answer (fs-manager's cap on this context's
 * plain-IPC requests in flight, docs/architecture/33-completion-ports.md,
 * "Plain IPC") says nothing about the request: it is sent again, a yield apart,
 * up to FS_INFLIGHT_RETRY_LIMIT tries, while WASMOS_ERR_FS_BUSY is final; a
 * full fs-manager queue is retried likewise up to
 * FS_SEND_RETRY_LIMIT sends. Before the send the endpoint awaits fs-manager
 * (ipc_peer_await), so its end is reported even before it ever answered.
 *
 * Returns the response, or null with g_fsLastError set: the packed code an
 * FS_IPC_ERROR carried, WASMOS_PEER_GONE when fs-manager has ended or ends
 * before it answers (a send that finds its endpoint gone included),
 * WASMOS_ERR_FS_NOT_READY without an fs-manager or a loop, or
 * WASMOS_ERR_FS_BACKEND_IPC for a send that failed otherwise, a queue still
 * full after FS_SEND_RETRY_LIMIT sends, or an answer that is neither.
 */
function fsRequest(type: i32, arg0: i32, arg1: i32, arg2: i32, arg3: i32): FsResponse | null {
    const endpoint = fs_endpoint();
    if (endpoint < 0) {
        g_fsLastError = WASMOS_ERR_FS_NOT_READY;
        return null;
    }
    const loop = fsLoop();
    const request = g_fsRequest;
    if (loop === null || request === null) {
        g_fsLastError = WASMOS_ERR_FS_NOT_READY;
        return null;
    }
    if (ipc_peer_await(loop.receiverEndpoint, endpoint) == WASMOS_NOENT) {
        g_fsLastError = WASMOS_PEER_GONE;
        return null;
    }
    g_fsAwaited = endpoint;

    let inflightTries = 1;
    let fullSends = 1;
    for (;;) {
        request.init(request.replyStatus);
        const future = request.send(
            loop,
            endpoint,
            loop.receiverEndpoint,
            type,
            arg0,
            arg1,
            arg2,
            arg3,
        );
        if (future === null) {
            g_fsLastError = WASMOS_ERR_FS_BACKEND_IPC;
            return null;
        }
        if (future.state == FutureState.Failed) {
            // The send failed: settled before anything was in flight.
            if (future.status == WASMOS_FULL && fullSends < FS_SEND_RETRY_LIMIT) {
                fullSends++;
                thread_yield();
                continue;
            }
            // The endpoint was fs-manager's when it was awaited: gone now, it
            // has ended.
            g_fsLastError =
                future.status == WASMOS_NOENT || future.status == WASMOS_PEER_GONE
                    ? WASMOS_PEER_GONE
                    : WASMOS_ERR_FS_BACKEND_IPC;
            return null;
        }
        g_fsInFlight = true;
        while (future.state == FutureState.Pending) {
            loop.poll(1);
        }
        g_fsInFlight = false;
        if (future.state != FutureState.Failed) {
            const reply = request.reply;
            g_fsLastError = 0;
            return new FsResponse(reply.arg0, reply.arg1, reply.arg2, reply.arg3);
        }
        const code = future.status;
        if (code == WASMOS_ERR_FS_CLIENT_INFLIGHT && inflightTries < FS_INFLIGHT_RETRY_LIMIT) {
            inflightTries++;
            thread_yield();
            continue;
        }
        g_fsLastError = code;
        return null;
    }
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
     * failure.
     *
     * One request per call, so a short array is normal. `maxLen` bounds the
     * request; 0 or a value above the transfer-buffer size means "as much as one
     * transfer buffer holds". The whole file is read by fs.readFile, which loops
     * over this.
     */
    read(maxLen: i32 = 0): Uint8Array | null {
        const bufferLimit = xfer_buffer_size();
        if (bufferLimit <= 0) {
            return null;
        }

        let requested = maxLen;
        if (requested <= 0 || requested > bufferLimit) {
            requested = bufferLimit;
        }

        // Own a buffer and grant the FS manager R|W so the backend can fill it.
        const bid = xfer_buffer_acquire(requested);
        if (bid < 0) {
            return null;
        }
        const b1 = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (b1 < 0) {
            xfer_buffer_release(bid);
            return null;
        }
        const response = fsRequest(FS_IPC_READ_REQ, this.fd, requested, bid, b1);
        if (response == null) {
            xfer_buffer_release(bid);
            return null;
        }
        const readLen = response.arg0;
        if (readLen < 0 || readLen > requested) {
            xfer_buffer_release(bid);
            return null;
        }
        if (readLen == 0) {
            xfer_buffer_release(bid);
            return new Uint8Array(0);
        }

        const buffer = new Uint8Array(readLen);
        const rc = xfer_buffer_read(bid, buffer.dataStart as i32, readLen, 0);
        xfer_buffer_release(bid);
        if (rc != 0) {
            return null;
        }
        return buffer;
    }

    /**
     * Releases the descriptor at the FS manager. True only when the manager
     * reported success; the descriptor is not cleared here, so closing twice
     * sends a second request.
     */
    close(): bool {
        const response = fsRequest(FS_IPC_CLOSE_REQ, this.fd, 0, 0, 0);
        return response != null && response.arg0 == 0;
    }

    /**
     * Writes `buffer` at the file's current offset and returns how many bytes
     * the FS manager accepted, or, when nothing at all could be written, the
     * negative packed code (abi/errors.yaml) of what stopped it:
     *
     * - the code xfer_buffer_size, xfer_buffer_acquire, xfer_buffer_borrow or
     *   xfer_buffer_write refused with, or WASMOS_ERR_FS_BUFFER when the
     *   transfer-buffer kind reports no capacity;
     * - the code of the request that failed, as fsLastError() reports it: the
     *   one the filesystem's error reply carried, WASMOS_ERR_FS_NOT_READY, or
     *   WASMOS_ERR_FS_BACKEND_IPC;
     * - a negative count in the filesystem's response, passed on as it is;
     * - WASMOS_ERR_FS_BACKEND_IPC for a response that claims more bytes than
     *   the chunk held, as for any reply fsRequest cannot accept.
     *
     * Chunked over the transfer buffer: a chunk only partially accepted ends the
     * loop, so a short return is a real short write. A failure after some bytes
     * went out reports those bytes rather than the error, so a return below
     * `buffer.length` does not distinguish a short write from a failed one.
     */
    write(buffer: Uint8Array): i32 {
        const bufferLimit = xfer_buffer_size();
        if (bufferLimit <= 0) {
            return bufferLimit < 0 ? bufferLimit : WASMOS_ERR_FS_BUFFER;
        }

        // Own one buffer and grant the FS manager once; reuse both across the whole
        // chunk loop (a per-chunk re-grant would fail ALREADY_BORROWED). release()
        // cascade-revokes the grant.
        const bid = xfer_buffer_acquire(bufferLimit);
        if (bid < 0) {
            return bid;
        }
        const b1 = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (b1 < 0) {
            xfer_buffer_release(bid);
            return b1;
        }
        let done = 0;
        // 0, or the negative code that ended the loop early.
        let failure = 0;
        while (done < buffer.length) {
            let chunkLen = buffer.length - done;
            if (chunkLen > bufferLimit) {
                chunkLen = bufferLimit;
            }
            const copied = xfer_buffer_write(bid, (buffer.dataStart as i32) + done, chunkLen, 0);
            if (copied != 0) {
                failure = copied;
                break;
            }
            const response = fsRequest(FS_IPC_WRITE_REQ, this.fd, chunkLen, bid, b1);
            if (response == null) {
                failure = g_fsLastError;
                break;
            }
            if (response.arg0 < 0) {
                failure = response.arg0;
                break;
            }
            if (response.arg0 > chunkLen) {
                failure = WASMOS_ERR_FS_BACKEND_IPC;
                break;
            }
            done += response.arg0;
            if (response.arg0 == 0 || response.arg0 != chunkLen) {
                break;
            }
        }
        xfer_buffer_release(bid);
        if (failure != 0 && done == 0) {
            return failure;
        }
        return done;
    }

    /**
     * Moves the file offset to `offset` bytes from the SEEK_SET / SEEK_CUR /
     * SEEK_END origin and returns the new absolute offset, or the negative
     * packed code (abi/errors.yaml) the request failed with, as fsLastError()
     * reports it: the one the filesystem's error reply carried,
     * WASMOS_ERR_FS_NOT_READY, or WASMOS_ERR_FS_BACKEND_IPC. A negative offset
     * in the filesystem's response is passed on as it is. A target outside
     * [0, size] is refused by the backend; seeking past the end does not extend
     * the file.
     */
    seek(offset: i32, whence: i32): i32 {
        const response = fsRequest(FS_IPC_SEEK_REQ, this.fd, offset, whence, 0);
        if (response == null) {
            return g_fsLastError;
        }
        return response.arg0;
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
 * Synchronous filesystem access over the FS manager's IPC protocol. Every call
 * stages its payload through an owned transfer buffer, sends one request and
 * parks until the reply arrives.
 *
 * Failures collapse to null / false. When the filesystem refused the request,
 * fsLastError() names its packed WASMOS_ERR_FS_* code;
 * WASMOS_ERR_FS_CLIENT_INFLIGHT is retried before it is reported.
 */
export namespace fs {
    // Owner-push staging: own a buffer holding the NUL-terminated path, grant the
    // FS manager R|W over it, and return the handles + path length (excluding NUL).
    // The caller passes pathLen (arg0), bid (arg2) and b1 (arg3) to fsRequest, and
    // releases bid afterward; fs-manager unborrows b1 before replying.
    class StagedPath {
        constructor(
            public bid: i32,
            public b1: i32,
            public pathLen: i32,
        ) {}
    }

    function stagePath(path: string): StagedPath | null {
        const pathBytes = Uint8Array.wrap(String.UTF8.encode(path, true));
        const bufferLimit = xfer_buffer_size();
        if (bufferLimit <= 0 || pathBytes.length > bufferLimit) {
            return null;
        }
        const bid = xfer_buffer_acquire(pathBytes.length);
        if (bid < 0) {
            return null;
        }
        if (xfer_buffer_write(bid, pathBytes.dataStart as i32, pathBytes.length, 0) != 0) {
            xfer_buffer_release(bid);
            return null;
        }
        const b1 = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (b1 < 0) {
            xfer_buffer_release(bid);
            return null;
        }
        return new StagedPath(bid, b1, pathBytes.length - 1);
    }

    function openWithFlags(path: string, flags: i32): File | null {
        const s = stagePath(path);
        if (s == null) {
            return null;
        }
        const response = fsRequest(FS_IPC_OPEN_REQ, s.pathLen, flags, s.bid, s.b1);
        xfer_buffer_release(s.bid);
        if (response == null || response.arg0 < 0) {
            return null;
        }
        return new File(response.arg0);
    }

    /**
     * Opens an existing file for reading. Null when the path is missing, does
     * not fit the transfer buffer, or the open was refused.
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
        const s = stagePath(path);
        if (s == null) {
            return null;
        }
        const response = fsRequest(FS_IPC_STAT_REQ, s.pathLen, flags, s.bid, s.b1);
        xfer_buffer_release(s.bid);
        if (response == null || response.arg0 < 0) {
            return null;
        }
        return new FileStat(response.arg0, response.arg1 & S_IFMT);
    }

    /**
     * Creates a symbolic link at `linkPath` holding `target` verbatim. The
     * target need not exist. False when staging failed, an entry exists at
     * `linkPath`, or the filesystem has no links (FAT).
     */
    export function symlink(target: string, linkPath: string): bool {
        const link = Uint8Array.wrap(String.UTF8.encode(linkPath, true));
        const tgt = Uint8Array.wrap(String.UTF8.encode(target, true));
        const bufferLimit = xfer_buffer_size();
        // The link path at 0 and the target after its NUL, each
        // NUL-terminated: FS_IPC_SYMLINK_REQ's layout.
        const total = link.length + tgt.length;
        if (link.length <= 1 || tgt.length <= 1 || bufferLimit <= 0 || total > bufferLimit) {
            return false;
        }
        const bid = xfer_buffer_acquire(total);
        if (bid < 0) {
            return false;
        }
        if (
            xfer_buffer_write(bid, link.dataStart as i32, link.length, 0) != 0 ||
            xfer_buffer_write(bid, tgt.dataStart as i32, tgt.length, link.length) != 0
        ) {
            xfer_buffer_release(bid);
            return false;
        }
        const b1 = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (b1 < 0) {
            xfer_buffer_release(bid);
            return false;
        }
        const response = fsRequest(FS_IPC_SYMLINK_REQ, link.length - 1, tgt.length - 1, bid, b1);
        xfer_buffer_release(bid);
        return response != null && response.arg0 == 0;
    }

    /**
     * Returns the target of the symbolic link `path`, or null when staging
     * failed or the last component is not a link.
     */
    export function readLink(path: string): string | null {
        const p = Uint8Array.wrap(String.UTF8.encode(path, true));
        const cap = xfer_buffer_size();
        if (p.length <= 1 || cap <= 0 || p.length > cap) {
            return null;
        }
        // One buffer of the full transfer size carries the path in and the
        // target out, so every target fs-manager can resolve fits.
        const bid = xfer_buffer_acquire(cap);
        if (bid < 0) {
            return null;
        }
        if (xfer_buffer_write(bid, p.dataStart as i32, p.length, 0) != 0) {
            xfer_buffer_release(bid);
            return null;
        }
        const b1 = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (b1 < 0) {
            xfer_buffer_release(bid);
            return null;
        }
        const response = fsRequest(FS_IPC_READLINK_REQ, p.length - 1, cap, bid, b1);
        let result: string | null = null;
        if (response != null && response.arg0 > 0 && response.arg0 <= cap) {
            const out = new Uint8Array(response.arg0);
            if (xfer_buffer_read(bid, out.dataStart as i32, response.arg0, 0) == 0) {
                result = String.UTF8.decodeUnsafe(out.dataStart, response.arg0, false);
            }
        }
        xfer_buffer_release(bid);
        return result;
    }

    /** Removes a file. False when the backend refused it or staging failed. */
    export function unlink(path: string): bool {
        const s = stagePath(path);
        if (s == null) {
            return false;
        }
        const response = fsRequest(FS_IPC_UNLINK_REQ, s.pathLen, 0, s.bid, s.b1);
        xfer_buffer_release(s.bid);
        return response != null && response.arg0 == 0;
    }

    /** Creates a directory. False when staging or the backend refused it. */
    export function mkdir(path: string): bool {
        const s = stagePath(path);
        if (s == null) {
            return false;
        }
        const response = fsRequest(FS_IPC_MKDIR_REQ, s.pathLen, 0, s.bid, s.b1);
        xfer_buffer_release(s.bid);
        return response != null && response.arg0 == 0;
    }

    /** Removes a directory. False when staging or the backend refused it. */
    export function rmdir(path: string): bool {
        const s = stagePath(path);
        if (s == null) {
            return false;
        }
        const response = fsRequest(FS_IPC_RMDIR_REQ, s.pathLen, 0, s.bid, s.b1);
        xfer_buffer_release(s.bid);
        return response != null && response.arg0 == 0;
    }

    /**
     * Lists the current directory as text -- one line per entry, a directory's
     * with a trailing '/' and a symbolic link's with a trailing "/@" -- or null
     * on failure.
     *
     * The listing is fetched chunk by chunk through one transfer buffer lent to
     * the FS manager (FS_IPC_READDIR_REQ). `maxLen` bounds the text returned; a
     * listing that does not fit is truncated, possibly mid-line, and the rest is
     * not asked for.
     */
    export function readDir(maxLen: i32 = 512): string | null {
        if (maxLen <= 1) {
            return null;
        }
        const chunkMax = xfer_buffer_size();
        if (chunkMax <= 0) {
            return null;
        }
        const bid = xfer_buffer_acquire(chunkMax);
        if (bid < 0) {
            return null;
        }
        const grant = xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW);
        if (grant < 0) {
            xfer_buffer_release(bid);
            return null;
        }
        const out = new Uint8Array(maxLen);
        let done: i32 = 0;
        let cursor: i32 = 0;
        let failed = false;
        while (true) {
            const r = fsRequest(FS_IPC_READDIR_REQ, cursor, chunkMax, bid, grant);
            if (r == null || r.arg1 < 0 || r.arg1 > chunkMax || r.arg3 < 0) {
                failed = true;
                break;
            }
            let take = r.arg1;
            if (take > maxLen - done) {
                take = maxLen - done;
            }
            if (take > 0 && xfer_buffer_read(bid, (out.dataStart as i32) + done, take, 0) != 0) {
                failed = true;
                break;
            }
            done += take;
            if (r.arg3 == 0 || done == maxLen) {
                break;
            }
            cursor = r.arg3;
        }
        xfer_buffer_release(bid);
        if (failed) {
            return null;
        }
        return String.UTF8.decodeUnsafe(out.dataStart, done, false);
    }

    /**
     * Opens `path`, reads it to the end and returns the whole contents, or null
     * when the open or any read failed (the file is closed either way).
     *
     * Chunks are accumulated and then copied into one array, so the file is held
     * twice in memory at the end of the call. The loop stops at the first chunk
     * shorter than one transfer buffer, which is what marks the end of the file
     * for this protocol.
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
            if (chunk.length < xfer_buffer_size()) {
                break;
            }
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
