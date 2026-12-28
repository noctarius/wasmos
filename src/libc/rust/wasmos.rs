#![allow(dead_code)]

use core::fmt::{self, Write};

/// Stackless coroutines, futures/promises, the IPC event loop and the typed
/// asynchronous filesystem operations; see `coroutine.rs` for the contracts.
pub mod coroutine;
/// The CBOR reader and writer of libcbor.wlp, for a module that names
/// libcbor.wlp in its manifest's [libraries] needed; see `libcbor.rs`.
pub mod libcbor;
/// The crypto API of libtls.wlp, for a module that names libtls.wlp in its
/// manifest's [libraries] needed; see `libtls.rs`.
pub mod libtls;
/// SVG and TinyVG images of libvg.wlp, for a module that names libvg.wlp in
/// its manifest's [libraries] needed; see `libvg.rs`.
pub mod libvg;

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
const FS_IPC_ERROR: i32 = 0x4FF;
/// FS_PATH_NOFOLLOW (abi/constants.yaml): STAT reports a final link itself.
const FS_PATH_NOFOLLOW: i32 = 0x20000;

/// WASMOS_IPC_HANGUP (abi/opcodes.yaml) and WASMOS_NOENT (abi/errors.yaml).
const WASMOS_IPC_HANGUP: i32 = 0xFF03;
const WASMOS_NOENT: i32 = -4;

// `whence` values for fs::File::seek: the new offset is measured from the start
// of the file, from the current offset, or from the file size. The FS backend
// refuses a resulting offset outside [0, size], so seeking past the end fails
// instead of extending the file.
pub const SEEK_SET: i32 = 0;
pub const SEEK_CUR: i32 = 1;
pub const SEEK_END: i32 = 2;
// File-type bits of fs::Stat::mode, POSIX-valued: mask with S_IFMT and
// compare. `stat` masks off everything else. Only `lstat` reports S_IFLNK;
// `stat` follows a link to what it names.
pub const S_IFMT: u32 = 0xF000;
pub const S_IFREG: u32 = 0x8000;
pub const S_IFDIR: u32 = 0x4000;
pub const S_IFLNK: u32 = 0xA000;
// A character device: a sysfs stream such as /dev/null (no size).
pub const S_IFCHR: u32 = 0x2000;
// Open flags, POSIX-valued. Bit 0 is the access mode (O_RDONLY or O_WRONLY);
// O_APPEND, O_CREAT and O_TRUNC are modifiers the FS backend accepts only
// alongside O_WRONLY, O_NOFOLLOW with either. There is no read/write mode: any
// other bit is rejected.
pub const O_RDONLY: i32 = 0;
pub const O_WRONLY: i32 = 1;
pub const O_APPEND: i32 = 0x0008;
pub const O_CREAT: i32 = 0x0040;
pub const O_TRUNC: i32 = 0x0200;
/// Refuse to open a symbolic link named by the last component; a link earlier in
/// the path is still followed. The value is FS_PATH_NOFOLLOW
/// (abi/constants.yaml).
pub const O_NOFOLLOW: i32 = 0x20000;
const XFER_GRANT_RW: i32 = 0x3;

#[link(wasm_import_module = "wasmos")]
unsafe extern "C" {
    fn console_write(ptr: i32, len: i32) -> i32;
    fn console_read(ptr: i32, len: i32) -> i32;
    fn proc_exit(status: i32) -> i32;
    fn ipc_create_endpoint() -> i32;
    fn ipc_send(
        destination_endpoint: i32,
        source_endpoint: i32,
        msg_type: i32,
        request_id: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ) -> i32;
    // `out` is a linear-memory offset on wasm32; declaring it a pointer lets
    // the host unit tests stub the call with a native address.
    fn ipc_recv_messages(endpoint: i32, out: *mut ipc::Reply, len: i32) -> i32;
    fn ipc_try_recv_messages(endpoint: i32, out: *mut ipc::Reply, len: i32) -> i32;
    fn ipc_peer_await(waiter: i32, awaited: i32) -> i32;
    fn fs_endpoint() -> i32;
    fn xfer_buffer_size() -> i32;
    fn xfer_buffer_acquire(minimum_size: i32) -> i32;
    fn xfer_buffer_borrow(grantee_endpoint: i32, buffer_id: i32, flags: i32) -> i32;
    fn xfer_buffer_release(buffer_id: i32) -> i32;
    fn xfer_buffer_write(buffer_id: i32, ptr: i32, len: i32, offset: i32) -> i32;
    fn xfer_buffer_read(buffer_id: i32, ptr: i32, len: i32, offset: i32) -> i32;
    fn spawn_info_buffer() -> i32;
    fn thread_gettid() -> i32;
    fn thread_yield() -> i32;
    fn mutex_try_lock(ptr: i32) -> i32;
    fn mutex_unlock(ptr: i32) -> i32;
}

/// Failure modes of this module. A request the filesystem refuses fails with
/// `Fs`, carrying its packed code unchanged (abi/errors.yaml); the rest are
/// this module's own.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Error {
    /// A reply arrived but did not match the request: an unexpected message
    /// type, an error reply carrying no code, or a field out of the range the
    /// protocol allows.
    BadResponse,
    /// The path plus its NUL does not fit the transfer buffer the FS manager
    /// reads it from.
    BufferTooSmall,
    /// A host call refused the operation (console write, transfer-buffer
    /// read/write/borrow, or IPC send/receive), or formatting failed.
    HostCallFailed,
    /// A caller-supplied argument is unusable: an empty path, or a `readline`
    /// buffer with no room for a byte plus the NUL terminator.
    InvalidArgument,
    /// The path plus its NUL exceeds the 256-byte staging buffer.
    NameTooLong,
    /// A prerequisite does not exist yet: no FS service has registered, no
    /// endpoint could be created, or no transfer buffer could be acquired.
    NotAvailable,
    /// The server of an IPC call has no owner, or its owner ended before
    /// answering (`ipc::call`).
    PeerGone,
    /// The filesystem refused the request; the value is the negative packed
    /// code its error reply carried: a `WASMOS_ERR_FS_*` code such as
    /// `WASMOS_ERR_FS_NOT_FOUND`, or a backend's own (a sysfs file's
    /// `WASMOS_ERR_HRNG_*`), which fs-manager relays unchanged.
    Fs(i32),
}

/// `WASMOS_ERR_FS_CLIENT_INFLIGHT` (abi/errors.yaml): fs-manager refused the
/// request because this context already has 16 plain-IPC requests in flight
/// (docs/architecture/33-completion-ports.md, "Plain IPC"). It says nothing
/// about the request itself, which goes again; it is the one retryable fs
/// code, and `WASMOS_ERR_FS_BUSY` is final.
const WASMOS_ERR_FS_CLIENT_INFLIGHT: i32 = -0x0004_0033;

/// How many `WASMOS_ERR_FS_CLIENT_INFLIGHT` answers one FS request takes before
/// it reports CLIENT_INFLIGHT, as the C binding does
/// (`WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT`, libsys.h).
const FS_INFLIGHT_RETRY_LIMIT: u32 = 256;

static mut G_FS_REPLY_ENDPOINT: i32 = -1;
static mut G_FS_REQUEST_ID: i32 = 1;
static mut G_IPC_REPLY_ENDPOINT: i32 = -1;
static mut G_IPC_REQUEST_ID: i32 = 1;
/// The process-startup contract, mirroring `wasmos_spawn_info_t` in
/// `wasmos_spawn_info.h`. Field order and widths are the wire layout: the header
/// is read straight out of the spawn-info transfer buffer.
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct SpawnInfo {
    magic: u32,
    version: u32,
    header_size: u32,
    proc_endpoint: u32,
    tty: u32,
    module_count: u32,
    module_index: u32,
    args_off: u32,
    args_len: u32,
}

/// 'W','S','P','I' packed high byte first (WASMOS_SPAWN_INFO_MAGIC).
const SPAWN_INFO_MAGIC: u32 = 0x5753_5049;

static mut G_SPAWN_INFO: SpawnInfo = SpawnInfo {
    magic: 0,
    version: 0,
    header_size: 0,
    proc_endpoint: 0,
    tty: 0,
    module_count: 0,
    module_index: 0,
    args_off: 0,
    args_len: 0,
};

const CLI_ARGS_BUF_LEN: usize = 256;
const CLI_ARGS_MAX: usize = 16;
static mut G_CLI_ARGS_RAW: [u8; CLI_ARGS_BUF_LEN] = [0; CLI_ARGS_BUF_LEN];
/// (offset, length) into `G_CLI_ARGS_RAW` per parsed argument.
static mut G_CLI_ARG_SPANS: [(usize, usize); CLI_ARGS_MAX] = [(0, 0); CLI_ARGS_MAX];
static mut G_CLI_ARGC: usize = 0;

/// Reads this process's spawn-info header into `G_SPAWN_INFO`.
///
/// The whole record is zeroed unless the read succeeds AND the magic matches, so
/// a buffer that is absent, short, or not a spawn-info record leaves every
/// accessor reporting 0 rather than whatever bytes were there.
fn load_spawn_info() {
    unsafe {
        G_SPAWN_INFO = SpawnInfo::default();
        let bid = spawn_info_buffer();
        if bid <= 0 {
            return;
        }
        let ptr = core::ptr::addr_of_mut!(G_SPAWN_INFO) as usize as i32;
        let size = core::mem::size_of::<SpawnInfo>() as i32;
        if xfer_buffer_read(bid, ptr, size, 0) != 0 || G_SPAWN_INFO.magic != SPAWN_INFO_MAGIC {
            G_SPAWN_INFO = SpawnInfo::default();
        }
    }
}

/// Reads the argument list that follows the header and splits it into spans.
///
/// The list holds each argument followed by a NUL, so an argument is every
/// byte up to its NUL, spaces included (matching the Zig and C ports). At most
/// `CLI_ARGS_MAX` arguments and `CLI_ARGS_BUF_LEN` bytes survive; an argument
/// cut by that bound (no NUL in what was read) is dropped whole.
fn parse_cli_args() {
    unsafe {
        G_CLI_ARGC = 0;
        if G_SPAWN_INFO.magic != SPAWN_INFO_MAGIC || G_SPAWN_INFO.args_len == 0 {
            return;
        }
        let bid = spawn_info_buffer();
        if bid <= 0 {
            return;
        }
        let mut n = G_SPAWN_INFO.args_len as usize;
        if n > CLI_ARGS_BUF_LEN {
            n = CLI_ARGS_BUF_LEN;
        }
        let raw = core::ptr::addr_of_mut!(G_CLI_ARGS_RAW) as usize as i32;
        if xfer_buffer_read(bid, raw, n as i32, G_SPAWN_INFO.args_off as i32) != 0 {
            return;
        }

        let mut start = 0usize;
        let mut pos = 0usize;
        while pos < n && G_CLI_ARGC < CLI_ARGS_MAX {
            if G_CLI_ARGS_RAW[pos] == 0 {
                G_CLI_ARG_SPANS[G_CLI_ARGC] = (start, pos - start);
                G_CLI_ARGC += 1;
                start = pos + 1;
            }
            pos += 1;
        }
    }
}

/// Borrows one parsed argument out of the static blob.
///
/// The blob lives for the life of the process, hence the `'static` lifetime.
/// Non-UTF-8 bytes yield an empty string rather than a panic: this is a
/// `panic=abort` guest with no unwinder, so a malformed argument must not be
/// able to kill it.
fn cli_arg(index: usize) -> &'static str {
    unsafe {
        if index >= G_CLI_ARGC {
            return "";
        }
        let (off, len) = G_CLI_ARG_SPANS[index];
        let base = core::ptr::addr_of!(G_CLI_ARGS_RAW) as *const u8;
        let bytes = core::slice::from_raw_parts(base.add(off), len);
        core::str::from_utf8(bytes).unwrap_or("")
    }
}

/// Values the process manager passed at spawn time.
///
/// Every value comes from the spawn-info buffer (`wasmos_spawn_info.h`), which
/// `wasmos_main` loads before calling the guest. A module entered through
/// anything other than `wasmos_main` sees zeros throughout.
pub mod startup {
    use super::{G_SPAWN_INFO, SPAWN_INFO_MAGIC};

    /// Legacy accessor: index 0 is the process-manager endpoint, 1..3 are 0.
    ///
    /// The four `wasmos_main` entry-arg registers this once returned are dead —
    /// `pm_apply_entry_bindings` (process_manager_spawn.c) passes zeros in all
    /// four — so index 0 is served from spawn-info instead, matching the C, Zig
    /// and AssemblyScript ports. Prefer `proc_endpoint()`.
    pub fn arg(index: usize) -> i32 {
        if index == 0 {
            return proc_endpoint();
        }
        0
    }

    /// IPC endpoint of the process manager, for spawn/exit protocol requests.
    /// 0 when no spawn info was loaded.
    pub fn proc_endpoint() -> i32 {
        unsafe { G_SPAWN_INFO.proc_endpoint as i32 }
    }

    /// Id of the controlling TTY the process manager allocated, 0 when none was
    /// allocated or no spawn info was loaded.
    pub fn tty() -> i32 {
        unsafe { G_SPAWN_INFO.tty as i32 }
    }

    /// Number of boot modules in this process's boot list.
    pub fn module_count() -> u32 {
        unsafe { G_SPAWN_INFO.module_count }
    }

    /// This module's index in that boot list, 0 when not applicable.
    pub fn module_index() -> u32 {
        unsafe { G_SPAWN_INFO.module_index }
    }

    /// Whether a spawn-info record was loaded and validated for this process.
    pub fn available() -> bool {
        unsafe { G_SPAWN_INFO.magic == SPAWN_INFO_MAGIC }
    }
}

/// Recursive mutex whose state lives in guest memory and whose arbitration is
/// done by the kernel, layout-compatible with `wasmos_mutex_t`.
///
/// The kernel link tables export no `wasmos.mutex_try_lock` / `mutex_unlock`
/// (FIXME(user-mutex-import) in `src/libc/include/wasmos/api.h`), so a module
/// that actually calls these fails to instantiate on an unresolved import.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub struct Mutex {
    /// Thread id of the current owner, 0 when unlocked. Written by the kernel.
    pub owner_tid: u32,
    /// Number of unmatched acquisitions held by the owner.
    pub recursion_depth: u32,
}

impl Mutex {
    /// An unlocked mutex, usable in a `static`.
    pub const fn new() -> Self {
        Self {
            owner_tid: 0,
            recursion_depth: 0,
        }
    }

    /// Resets to the unlocked state. Zeroing a mutex another thread holds loses
    /// that ownership, so only init one nobody has locked.
    pub fn init(&mut self) {
        self.owner_tid = 0;
        self.recursion_depth = 0;
    }

    /// Thread id of the calling thread, as the kernel records it in `owner_tid`.
    pub fn current_tid() -> i32 {
        unsafe { thread_gettid() }
    }

    /// One acquisition attempt: 0 when the mutex is now held by this thread
    /// (raising `recursion_depth` if it already was), 1 when another thread owns
    /// it, negative on error. Never blocks.
    pub fn try_lock(&mut self) -> i32 {
        unsafe { mutex_try_lock(self as *mut Self as usize as i32) }
    }

    /// Acquires the mutex, yielding the thread between attempts while another
    /// owner holds it. Returns 0 once held, or the negative code that ended the
    /// retry loop. A yield-spin, not a sleep.
    pub fn lock(&mut self) -> i32 {
        loop {
            let rc = self.try_lock();
            if rc != 1 {
                return rc;
            }
            unsafe {
                let _ = thread_yield();
            }
        }
    }

    /// Drops one acquisition, releasing the mutex when `recursion_depth` reaches
    /// zero. Returns 0 on success, negative when the caller is not the owner.
    pub fn unlock(&mut self) -> i32 {
        unsafe { mutex_unlock(self as *mut Self as usize as i32) }
    }
}

/// WASM export PM calls instead of `_start`.
///
/// Loads the spawn-info header and argv blob, then calls the guest's `main` with
/// the parsed arguments and reports its return value to PM. Takes no arguments:
/// every startup value comes from spawn-info. `proc_exit` does not return, so
/// the trailing return is unreachable in a live process.
#[no_mangle]
pub extern "C" fn wasmos_main() -> i32 {
    load_spawn_info();
    parse_cli_args();
    // The &str values borrow the static args blob; this array only has to
    // outlive the call, so it lives on this frame rather than in a static.
    let mut args: [&str; CLI_ARGS_MAX] = [""; CLI_ARGS_MAX];
    let argc = unsafe { G_CLI_ARGC };
    for (i, slot) in args.iter_mut().enumerate().take(argc) {
        *slot = cli_arg(i);
    }
    let rc = crate::main(&args[..argc]);
    unsafe {
        let _ = proc_exit(rc);
    }
    rc
}

fn raw_write(bytes: &[u8]) -> Result<(), Error> {
    if bytes.is_empty() {
        return Ok(());
    }

    let result = unsafe { console_write(bytes.as_ptr() as i32, bytes.len() as i32) };
    if result != 0 {
        return Err(Error::HostCallFailed);
    }
    Ok(())
}

fn ensure_ipc_reply_endpoint() -> Result<i32, Error> {
    unsafe {
        if G_IPC_REPLY_ENDPOINT >= 0 {
            return Ok(G_IPC_REPLY_ENDPOINT);
        }
        let ep = ipc_create_endpoint();
        if ep < 0 {
            return Err(Error::NotAvailable);
        }
        G_IPC_REPLY_ENDPOINT = ep;
        Ok(ep)
    }
}

fn next_ipc_request_id() -> i32 {
    unsafe {
        let id = G_IPC_REQUEST_ID;
        G_IPC_REQUEST_ID += 1;
        if G_IPC_REQUEST_ID < 1 {
            G_IPC_REQUEST_ID = 1;
        }
        id
    }
}

fn ensure_fs_reply_endpoint() -> Result<i32, Error> {
    unsafe {
        if G_FS_REPLY_ENDPOINT >= 0 {
            return Ok(G_FS_REPLY_ENDPOINT);
        }

        let endpoint = ipc_create_endpoint();
        if endpoint < 0 {
            return Err(Error::NotAvailable);
        }
        G_FS_REPLY_ENDPOINT = endpoint;
        Ok(endpoint)
    }
}

fn next_fs_request_id() -> i32 {
    unsafe {
        let request_id = G_FS_REQUEST_ID;
        G_FS_REQUEST_ID = G_FS_REQUEST_ID.wrapping_add(1);
        if G_FS_REQUEST_ID < 1 {
            G_FS_REQUEST_ID = 1;
        }
        request_id
    }
}

/// `fs_request`, reporting all four words of the FS_IPC_RESP.
///
/// TODO(#139): a synchronous exchange: the call blocks in a receive on the
/// reply endpoint until fs-manager answers, so a caller with an event loop of
/// its own stops serving it meanwhile, and an fs-manager that ends with the
/// request outstanding leaves the call waiting (the endpoint does not await it).
/// libc's file calls and the AssemblyScript binding wait on a loop instead.
fn fs_request_words(
    msg_type: i32,
    arg0: i32,
    arg1: i32,
    arg2: i32,
    arg3: i32,
) -> Result<[i32; 4], Error> {
    let endpoint = unsafe { fs_endpoint() };
    if endpoint < 0 {
        return Err(Error::NotAvailable);
    }

    let reply_endpoint = ensure_fs_reply_endpoint()?;
    let mut inflight_tries: u32 = 0;
    loop {
        let request_id = next_fs_request_id();
        if unsafe {
            ipc_send(
                endpoint,
                reply_endpoint,
                msg_type,
                request_id,
                arg0,
                arg1,
                arg2,
                arg3,
            )
        } != 0
        {
            return Err(Error::HostCallFailed);
        }
        // A reply carrying another request's id is a leftover from a call that
        // already returned; it is dropped and the wait goes on.
        let answer = loop {
            let message = ipc::recv(reply_endpoint)?;
            if message.request_id == request_id {
                break message;
            }
        };

        let code = answer.arg0;
        if answer.r#type == FS_IPC_RESP {
            return Ok([code, answer.arg1, answer.arg2, answer.arg3]);
        }
        if answer.r#type != FS_IPC_ERROR || code >= 0 {
            return Err(Error::BadResponse);
        }
        // Past fs-manager's cap on this context's requests in flight, the
        // process yields so one of them can be answered, and the request goes
        // again.
        inflight_tries += 1;
        if code == WASMOS_ERR_FS_CLIENT_INFLIGHT && inflight_tries < FS_INFLIGHT_RETRY_LIMIT {
            unsafe {
                let _ = thread_yield();
            }
            continue;
        }
        return Err(Error::Fs(code));
    }
}

fn fs_request(
    msg_type: i32,
    arg0: i32,
    arg1: i32,
    arg2: i32,
    arg3: i32,
) -> Result<(i32, i32), Error> {
    let words = fs_request_words(msg_type, arg0, arg1, arg2, arg3)?;
    Ok((words[0], words[1]))
}

unsafe extern "C" {
    fn timingsafe_bcmp(lhs: *const u8, rhs: *const u8, count: usize) -> i32;
    fn timingsafe_memcmp(lhs: *const u8, rhs: *const u8, count: usize) -> i32;
}

/// Comparisons for secrets, over libc's `timingsafe_bcmp` and
/// `timingsafe_memcmp` (string.h): every byte of both slices is read with no
/// data-dependent branch in libc's code or in WARP's; timing is best effort,
/// which neither the JIT nor the CPU promises. The lengths are not secret.
pub mod timingsafe {
    /// Whether `a` and `b` hold the same bytes; slices of different lengths
    /// are unequal, answered without reading them.
    pub fn eq(a: &[u8], b: &[u8]) -> bool {
        a.len() == b.len()
            && unsafe { super::timingsafe_bcmp(a.as_ptr(), b.as_ptr(), a.len()) } == 0
    }

    /// Orders `a` and `b` (equal lengths) by their first differing byte,
    /// compared unsigned: -1, 0 or 1; `None` for slices of different lengths.
    pub fn cmp(a: &[u8], b: &[u8]) -> Option<i32> {
        if a.len() != b.len() {
            return None;
        }
        Some(unsafe { super::timingsafe_memcmp(a.as_ptr(), b.as_ptr(), a.len()) })
    }
}

/// Console output and line input. Everything here goes to the process's console
/// (the kernel log / its terminal), not to a file descriptor.
pub mod std {
    use super::{console_read, fmt, raw_write, Error, Write};

    /// `core::fmt::Write` sink over the console, so `write!` can target it
    /// directly. Each `write_str` is one console host call; no buffering, and a
    /// refused write surfaces as `fmt::Error`.
    pub struct Writer;

    impl Write for Writer {
        fn write_str(&mut self, s: &str) -> fmt::Result {
            raw_write(s.as_bytes()).map_err(|_| fmt::Error)
        }
    }

    /// Writes `bytes` verbatim; no newline is added and no NUL is required. An
    /// empty slice is a no-op success.
    pub fn write(bytes: &[u8]) -> Result<(), Error> {
        raw_write(bytes)
    }

    /// Identical to `write`: the trailing newline C's `puts` adds is not added
    /// here.
    pub fn puts(bytes: &[u8]) -> Result<(), Error> {
        raw_write(bytes)
    }

    /// `print`'s sink: batches formatted text in a 256-byte stack buffer and
    /// writes it to the console when full and once at the end, as C `printf`
    /// does, so output of up to 256 bytes is one console write. A line of up to
    /// 255 bytes, newline included, fits one console record, so another
    /// writer's output cannot land inside it.
    struct BatchWriter {
        data: [u8; 256],
        len: usize,
    }

    impl BatchWriter {
        fn flush(&mut self) -> fmt::Result {
            let len = self.len;
            self.len = 0;
            raw_write(&self.data[..len]).map_err(|_| fmt::Error)
        }
    }

    impl Write for BatchWriter {
        fn write_str(&mut self, s: &str) -> fmt::Result {
            for &byte in s.as_bytes() {
                if self.len == self.data.len() {
                    self.flush()?;
                }
                self.data[self.len] = byte;
                self.len += 1;
            }
            Ok(())
        }
    }

    /// Formats `args` to the console in 256-byte batches (`BatchWriter`): there
    /// is no line-length limit, output of up to 256 bytes is one console write,
    /// and the batches written before a mid-format failure stay written. Any
    /// failure is reported as `Error::HostCallFailed`.
    pub fn print(args: fmt::Arguments<'_>) -> Result<(), Error> {
        let mut writer = BatchWriter {
            data: [0; 256],
            len: 0,
        };
        let formatted = writer.write_fmt(args);
        let flushed = writer.flush();
        formatted.and(flushed).map_err(|_| Error::HostCallFailed)
    }

    /// Alias of `print`, for guests written against the C API's name.
    pub fn printf(args: fmt::Arguments<'_>) -> Result<(), Error> {
        print(args)
    }

    /// Reads console bytes into `buffer` up to and including the first newline,
    /// NUL-terminates them, and returns the byte count excluding the NUL.
    ///
    /// The newline, when one arrived, is part of the count. Reads stop as soon
    /// as the console has no byte ready, so a short return is normal and does
    /// not mean end of input; this does not park until a full line exists. A
    /// `buffer` shorter than two bytes is `InvalidArgument`, a full buffer ends
    /// the read with the terminator in the last byte, and a host-call failure
    /// clears `buffer[0]` before returning `HostCallFailed`.
    pub fn readline(buffer: &mut [u8]) -> Result<usize, Error> {
        if buffer.len() <= 1 {
            return Err(Error::InvalidArgument);
        }
        let mut pos = 0usize;
        while pos + 1 < buffer.len() {
            let got = unsafe { console_read(buffer[pos..].as_mut_ptr() as i32, 1) };
            if got < 0 {
                buffer[0] = 0;
                return Err(Error::HostCallFailed);
            }
            if got == 0 {
                break;
            }
            pos += 1;
            if buffer[pos - 1] == b'\n' {
                break;
            }
        }
        buffer[pos] = 0;
        Ok(pos)
    }
}

/// Synchronous message passing. `call` and `recv` park the process in the kernel
/// until a message arrives; a component that must keep serving its own endpoint
/// while a request is outstanding uses `coroutine::EventLoop` instead.
pub mod ipc {
    use super::{
        ensure_ipc_reply_endpoint, ipc_create_endpoint, ipc_peer_await, ipc_recv_messages,
        ipc_send, ipc_try_recv_messages, next_ipc_request_id, Error, WASMOS_IPC_HANGUP,
        WASMOS_NOENT,
    };

    /// A received message in the layout `ipc_recv_messages` writes
    /// (`wasmos_ipc_message_t`, abi/hostcalls.yaml): 32 bytes, field for
    /// field. The four argument words are protocol-defined; `source` is the
    /// endpoint to address a reply to, `destination` the endpoint it arrived
    /// on.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct Reply {
        pub r#type: i32,
        pub request_id: i32,
        pub arg0: i32,
        pub arg1: i32,
        pub arg2: i32,
        pub arg3: i32,
        pub source: i32,
        pub destination: i32,
    }

    const _: () = assert!(core::mem::size_of::<Reply>() == 32);

    fn batch_bytes(out: &[Reply]) -> Result<i32, Error> {
        if out.is_empty() || out.len() > i32::MAX as usize / core::mem::size_of::<Reply>() {
            return Err(Error::InvalidArgument);
        }
        Ok((out.len() * core::mem::size_of::<Reply>()) as i32)
    }

    /// Receive up to `out.len()` messages queued on `endpoint` into `out`, in
    /// queue order, blocking only until the first arrives: one
    /// `ipc_recv_messages` host call. Returns how many were written (at least
    /// 1). A server drains a busy endpoint with `try_recv_batch` until it
    /// returns fewer than `out.len()`. `InvalidArgument` for an empty `out` or
    /// one whose byte size does not fit an i32; `HostCallFailed` on an invalid
    /// endpoint or a receive error.
    pub fn recv_batch(endpoint: i32, out: &mut [Reply]) -> Result<usize, Error> {
        let len = batch_bytes(out)?;
        let n = unsafe { ipc_recv_messages(endpoint, out.as_mut_ptr(), len) };
        if n <= 0 {
            return Err(Error::HostCallFailed);
        }
        Ok(n as usize)
    }

    /// Non-blocking `recv_batch`: returns the count written, 0 when none was
    /// queued. One `ipc_try_recv_messages` host call; the errors of
    /// `recv_batch`.
    pub fn try_recv_batch(endpoint: i32, out: &mut [Reply]) -> Result<usize, Error> {
        let len = batch_bytes(out)?;
        let n = unsafe { ipc_try_recv_messages(endpoint, out.as_mut_ptr(), len) };
        if n < 0 {
            return Err(Error::HostCallFailed);
        }
        Ok(n as usize)
    }

    /// Non-blocking `recv`: the next message queued on `endpoint`, or `None`
    /// when none is queued. One `ipc_try_recv_messages` host call.
    /// `HostCallFailed` on an invalid endpoint or a receive error.
    pub fn try_recv(endpoint: i32) -> Result<Option<Reply>, Error> {
        let mut message = [Reply::default()];
        Ok(if try_recv_batch(endpoint, &mut message)? == 0 {
            None
        } else {
            Some(message[0])
        })
    }

    /// Send a request to server and block until its reply arrives on the
    /// per-context managed reply endpoint: the first message carrying this
    /// call's request id AND sent from `server`, the rule `wasmos_ipc_call`
    /// applies. Every other message that lands there meanwhile is consumed and
    /// DISCARDED, so a component that must not lose those uses the coroutine
    /// event loop instead.
    ///
    /// Before sending, `call` registers an await on `server`
    /// (`ipc_peer_await`), so the kernel reports server's end on the reply
    /// endpoint even if it never answered; that hangup, or a server with no
    /// owner to begin with, returns `Error::PeerGone`
    /// (docs/architecture/09-process-and-ipc.md, "Peer Hangup"). There is no
    /// timeout: a server that lives and never answers blocks the caller
    /// indefinitely.
    pub fn call(
        server: i32,
        msg_type: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ) -> Result<Reply, Error> {
        let reply_ep = ensure_ipc_reply_endpoint()?;
        if unsafe { ipc_peer_await(reply_ep, server) } == WASMOS_NOENT {
            return Err(Error::PeerGone);
        }
        let request_id = next_ipc_request_id();
        if unsafe {
            ipc_send(
                server, reply_ep, msg_type, request_id, arg0, arg1, arg2, arg3,
            )
        } != 0
        {
            return Err(Error::HostCallFailed);
        }
        loop {
            let message = recv(reply_ep)?;
            if message.r#type == WASMOS_IPC_HANGUP && message.arg0 == server {
                return Err(Error::PeerGone);
            }
            if message.request_id == request_id && message.source == server {
                return Ok(message);
            }
        }
    }

    /// Block until a message arrives on endpoint (for servers).
    /// Parks the process indefinitely: no timeout, no interruption. Every
    /// message queued on `endpoint` is returned, replies and requests alike, so
    /// a server that also issues requests must demultiplex on `request_id`
    /// itself. One `ipc_recv_messages` host call. `HostCallFailed` on an
    /// invalid endpoint or a receive error.
    pub fn recv(endpoint: i32) -> Result<Reply, Error> {
        let mut message = [Reply::default()];
        recv_batch(endpoint, &mut message)?;
        Ok(message[0])
    }

    /// Send a reply from a server back to the caller's private reply endpoint.
    /// source should be the server's own service endpoint.
    /// destination should be req.source from the incoming request.
    /// `request_id` must be echoed from the request or the caller cannot match
    /// the reply. Returns once the message is queued, not once the peer has read
    /// it; `HostCallFailed` means the send itself was refused.
    pub fn reply(
        destination: i32,
        source: i32,
        msg_type: i32,
        request_id: i32,
        arg0: i32,
        arg1: i32,
        arg2: i32,
        arg3: i32,
    ) -> Result<(), Error> {
        if unsafe {
            ipc_send(
                destination,
                source,
                msg_type,
                request_id,
                arg0,
                arg1,
                arg2,
                arg3,
            )
        } != 0
        {
            return Err(Error::HostCallFailed);
        }
        Ok(())
    }

    /// Allocate a new message endpoint (for servers).
    pub fn create_endpoint() -> Result<i32, Error> {
        let ep = unsafe { ipc_create_endpoint() };
        if ep < 0 {
            return Err(Error::NotAvailable);
        }
        Ok(ep)
    }
}

/// Synchronous filesystem access over the FS manager's IPC protocol. Every call
/// stages its payload through an owned transfer buffer, sends one request, and
/// parks until the reply arrives.
pub mod fs {
    use super::{
        fs_endpoint, fs_request, fs_request_words, xfer_buffer_acquire, xfer_buffer_borrow,
        xfer_buffer_read, xfer_buffer_release, xfer_buffer_size, xfer_buffer_write, Error,
        FS_IPC_CLOSE_REQ, FS_IPC_MKDIR_REQ, FS_IPC_OPEN_REQ, FS_IPC_READDIR_REQ,
        FS_IPC_READLINK_REQ, FS_IPC_READ_REQ, FS_IPC_RMDIR_REQ, FS_IPC_SEEK_REQ, FS_IPC_STAT_REQ,
        FS_IPC_SYMLINK_REQ, FS_IPC_UNLINK_REQ, FS_IPC_WRITE_REQ, FS_PATH_NOFOLLOW, O_APPEND,
        O_CREAT, O_RDONLY, O_TRUNC, O_WRONLY, S_IFMT, XFER_GRANT_RW,
    };
    use crate::wasmos::coroutine::{EventLoop, FsRequest, Future};

    /// Result of `stat` and `lstat`: `size` is the file length in bytes, or a
    /// link's target length; `mode` carries only the `S_IFMT` type bits.
    #[derive(Clone, Copy, Debug, Eq, PartialEq)]
    pub struct Stat {
        pub size: u32,
        pub mode: u32,
    }

    /// An open file, holding the FS manager's client-side descriptor. Dropping
    /// it does not close the file -- only `close` does, and it consumes the
    /// handle so a descriptor cannot be closed twice from here.
    pub struct File {
        fd: i32,
    }

    /// Submit one filesystem request of `opcode` on `loop_`'s fs channel
    /// without blocking (`FsRequest::send`): `payload` is its request record
    /// (doc 33 "Request payloads"), copied before the call returns; the result
    /// lands in `dst`. The caller keeps `request` and `dst` alive until the
    /// returned future settles.
    pub fn request_async<'a>(
        loop_: &'a mut EventLoop,
        request: &'a mut FsRequest,
        opcode: u32,
        payload: &[u8],
        dst: Option<&'a mut [u8]>,
    ) -> Result<&'a mut Future, Error> {
        let endpoint = unsafe { fs_endpoint() };
        if endpoint < 0 {
            return Err(Error::NotAvailable);
        }
        request
            .send(loop_, endpoint, opcode, payload, dst)
            .ok_or(Error::HostCallFailed)
    }

    struct BorrowedBuffer {
        bid: i32,
        b1: i32,
    }

    impl Drop for BorrowedBuffer {
        fn drop(&mut self) {
            unsafe {
                let _ = xfer_buffer_release(self.bid);
            }
        }
    }

    struct StagedPath {
        xfer: BorrowedBuffer,
        path_len: usize,
    }

    fn borrow_fs_buffer(size: i32) -> Result<BorrowedBuffer, Error> {
        let bid = unsafe { xfer_buffer_acquire(size) };
        if bid < 0 {
            return Err(Error::NotAvailable);
        }
        let b1 = unsafe { xfer_buffer_borrow(fs_endpoint(), bid, XFER_GRANT_RW) };
        if b1 < 0 {
            unsafe {
                let _ = xfer_buffer_release(bid);
            }
            return Err(Error::HostCallFailed);
        }
        Ok(BorrowedBuffer { bid, b1 })
    }

    impl File {
        /// Reads up to `buffer.len()` bytes at the file's current offset and
        /// returns how many were stored.
        ///
        /// Loops over transfer-buffer-sized chunks, so a short reply ends the
        /// read: 0 means end of file, and a value below `buffer.len()` is not an
        /// error. An empty `buffer` is a 0-byte success that issues no request.
        /// The transfer buffer is released when the call returns, which also
        /// revokes the FS manager's borrow.
        pub fn read(&self, buffer: &mut [u8]) -> Result<usize, Error> {
            if buffer.is_empty() {
                return Ok(0);
            }

            let max_buffer = unsafe { xfer_buffer_size() };
            if max_buffer <= 0 {
                return Err(Error::NotAvailable);
            }
            let xfer = borrow_fs_buffer(max_buffer)?;

            let mut done = 0usize;
            while done < buffer.len() {
                let remaining = buffer.len() - done;
                let chunk_len = remaining.min(max_buffer as usize);
                let (chunk_read, _) = fs_request(
                    FS_IPC_READ_REQ,
                    self.fd,
                    chunk_len as i32,
                    xfer.bid,
                    xfer.b1,
                )?;
                if chunk_read < 0 {
                    return Err(Error::BadResponse);
                }
                if chunk_read == 0 {
                    break;
                }
                if chunk_read > max_buffer || chunk_read as usize > chunk_len {
                    return Err(Error::BadResponse);
                }
                let dst_ptr = unsafe { buffer.as_mut_ptr().add(done) } as i32;
                if unsafe { xfer_buffer_read(xfer.bid, dst_ptr, chunk_read, 0) } != 0 {
                    return Err(Error::HostCallFailed);
                }
                done += chunk_read as usize;
                if chunk_read as usize != chunk_len {
                    break;
                }
            }

            Ok(done)
        }

        /// Releases the descriptor at the FS manager, consuming the handle. A
        /// refusal fails with `Error::Fs`; the status word of a successful
        /// response is ignored.
        pub fn close(self) -> Result<(), Error> {
            let _ = fs_request(FS_IPC_CLOSE_REQ, self.fd, 0, 0, 0)?;
            Ok(())
        }

        /// Writes `buffer` at the file's current offset and returns how many
        /// bytes the FS manager accepted.
        ///
        /// Chunked like `read`: a chunk only partially accepted ends the loop,
        /// so a short return is a real short write rather than an error. An
        /// empty `buffer` is a 0-byte success that issues no request.
        pub fn write(&self, buffer: &[u8]) -> Result<usize, Error> {
            if buffer.is_empty() {
                return Ok(0);
            }

            let max_buffer = unsafe { xfer_buffer_size() };
            if max_buffer <= 0 {
                return Err(Error::NotAvailable);
            }
            let xfer = borrow_fs_buffer(max_buffer)?;

            let mut done = 0usize;
            while done < buffer.len() {
                let remaining = buffer.len() - done;
                let chunk_len = remaining.min(max_buffer as usize);
                if unsafe {
                    xfer_buffer_write(
                        xfer.bid,
                        buffer.as_ptr().add(done) as i32,
                        chunk_len as i32,
                        0,
                    )
                } != 0
                {
                    return Err(Error::HostCallFailed);
                }
                let (chunk_written, _) = fs_request(
                    FS_IPC_WRITE_REQ,
                    self.fd,
                    chunk_len as i32,
                    xfer.bid,
                    xfer.b1,
                )?;
                if chunk_written < 0 {
                    return Err(Error::BadResponse);
                }
                if chunk_written as usize > chunk_len {
                    return Err(Error::BadResponse);
                }
                done += chunk_written as usize;
                if chunk_written == 0 || chunk_written as usize != chunk_len {
                    break;
                }
            }

            Ok(done)
        }

        /// Moves the file offset to `offset` bytes from the `SEEK_SET` /
        /// `SEEK_CUR` / `SEEK_END` origin and returns the new absolute offset.
        /// A target outside [0, size] is refused by the backend
        /// (`WASMOS_ERR_FS_RANGE`); seeking past the end does not extend the file.
        pub fn seek(&self, offset: i32, whence: i32) -> Result<i32, Error> {
            let (position, _) = fs_request(FS_IPC_SEEK_REQ, self.fd, offset, whence, 0)?;
            if position < 0 {
                return Err(Error::BadResponse);
            }
            Ok(position)
        }
    }

    fn stage_path(path: &str) -> Result<StagedPath, Error> {
        let path_bytes = path.as_bytes();
        let max_buffer = unsafe { xfer_buffer_size() };
        let mut path_buf = [0u8; 256];

        if path_bytes.is_empty() {
            return Err(Error::InvalidArgument);
        }
        if max_buffer <= 0 {
            return Err(Error::NotAvailable);
        }
        if path_bytes.len() + 1 > path_buf.len() {
            return Err(Error::NameTooLong);
        }
        if path_bytes.len() + 1 > max_buffer as usize {
            return Err(Error::BufferTooSmall);
        }

        path_buf[..path_bytes.len()].copy_from_slice(path_bytes);
        path_buf[path_bytes.len()] = 0;

        let xfer = borrow_fs_buffer((path_bytes.len() + 1) as i32)?;
        if unsafe {
            xfer_buffer_write(
                xfer.bid,
                path_buf.as_ptr() as i32,
                (path_bytes.len() + 1) as i32,
                0,
            )
        } != 0
        {
            return Err(Error::HostCallFailed);
        }
        Ok(StagedPath {
            xfer,
            path_len: path_bytes.len(),
        })
    }

    fn open_with_flags(path: &str, flags: i32) -> Result<File, Error> {
        let staged = stage_path(path)?;

        let (fd, _) = fs_request(
            FS_IPC_OPEN_REQ,
            staged.path_len as i32,
            flags,
            staged.xfer.bid,
            staged.xfer.b1,
        )?;
        if fd < 0 {
            return Err(Error::BadResponse);
        }

        Ok(File { fd })
    }

    /// Opens an existing file for reading. `path` is borrowed for the call and
    /// must be non-empty and shorter than 256 bytes including its NUL. A missing
    /// file fails with `WASMOS_ERR_FS_NOT_FOUND`.
    pub fn open_read(path: &str) -> Result<File, Error> {
        open_with_flags(path, O_RDONLY)
    }

    /// Opens an existing file for writing at offset 0 without truncating it.
    /// Does not create the file.
    pub fn open_write(path: &str) -> Result<File, Error> {
        open_with_flags(path, O_WRONLY)
    }

    /// Creates the file if needed and truncates it to zero length.
    pub fn create(path: &str) -> Result<File, Error> {
        open_with_flags(path, O_WRONLY | O_CREAT | O_TRUNC)
    }

    /// Creates the file if needed and positions writes at the end.
    pub fn open_append(path: &str) -> Result<File, Error> {
        open_with_flags(path, O_WRONLY | O_CREAT | O_APPEND)
    }

    /// Returns the size and file-type bits of `path` without opening it,
    /// following a link at any component. `WASMOS_ERR_FS_NOT_FOUND` when the
    /// path does not exist.
    pub fn stat(path: &str) -> Result<Stat, Error> {
        stat_flags(path, 0)
    }

    /// `stat` that reports a symbolic link named by the last component itself:
    /// mode `S_IFLNK`, size the target's length.
    pub fn lstat(path: &str) -> Result<Stat, Error> {
        stat_flags(path, FS_PATH_NOFOLLOW)
    }

    fn stat_flags(path: &str, flags: i32) -> Result<Stat, Error> {
        let staged = stage_path(path)?;
        let (size, mode) = fs_request(
            FS_IPC_STAT_REQ,
            staged.path_len as i32,
            flags,
            staged.xfer.bid,
            staged.xfer.b1,
        )?;
        if size < 0 {
            return Err(Error::BadResponse);
        }

        Ok(Stat {
            size: size as u32,
            mode: mode as u32 & S_IFMT,
        })
    }

    /// Creates a symbolic link at `link_path` holding `target` verbatim. The
    /// target need not exist. An existing entry at `link_path` fails with
    /// `WASMOS_ERR_FS_EXISTS`, a filesystem with no links (FAT) with
    /// `WASMOS_ERR_FS_UNSUPPORTED`.
    pub fn symlink(target: &str, link_path: &str) -> Result<(), Error> {
        let link = link_path.as_bytes();
        let tgt = target.as_bytes();
        if link.is_empty() || tgt.is_empty() {
            return Err(Error::InvalidArgument);
        }
        let max_buffer = unsafe { xfer_buffer_size() };
        if max_buffer <= 0 {
            return Err(Error::NotAvailable);
        }
        // The link path at 0 and the target at link.len() + 1, each
        // NUL-terminated: FS_IPC_SYMLINK_REQ's layout.
        let total = link.len() + tgt.len() + 2;
        if total > max_buffer as usize {
            return Err(Error::BufferTooSmall);
        }
        let xfer = borrow_fs_buffer(total as i32)?;
        let nul = [0u8; 1];
        let target_at = (link.len() + 1) as i32;
        let failed = unsafe {
            xfer_buffer_write(xfer.bid, link.as_ptr() as i32, link.len() as i32, 0) != 0
                || xfer_buffer_write(xfer.bid, nul.as_ptr() as i32, 1, target_at - 1) != 0
                || xfer_buffer_write(xfer.bid, tgt.as_ptr() as i32, tgt.len() as i32, target_at)
                    != 0
                || xfer_buffer_write(xfer.bid, nul.as_ptr() as i32, 1, (total - 1) as i32) != 0
        };
        if failed {
            return Err(Error::HostCallFailed);
        }
        let _ = fs_request(
            FS_IPC_SYMLINK_REQ,
            link.len() as i32,
            tgt.len() as i32,
            xfer.bid,
            xfer.b1,
        )?;
        Ok(())
    }

    /// Copies the target of the symbolic link `path` into `buffer`, at most
    /// `buffer.len()` bytes and with no NUL appended, and returns how many were
    /// copied. A path whose last component is not a link fails with
    /// `WASMOS_ERR_FS_NOT_SYMLINK`.
    pub fn read_link(path: &str, buffer: &mut [u8]) -> Result<usize, Error> {
        let p = path.as_bytes();
        if p.is_empty() || buffer.is_empty() {
            return Err(Error::InvalidArgument);
        }
        let cap = unsafe { xfer_buffer_size() };
        if cap <= 0 {
            return Err(Error::NotAvailable);
        }
        if p.len() + 1 > cap as usize {
            return Err(Error::BufferTooSmall);
        }
        // One buffer of the full transfer size carries the path in and the
        // target out, so every target fs-manager can resolve fits.
        let xfer = borrow_fs_buffer(cap)?;
        let nul = [0u8; 1];
        let failed = unsafe {
            xfer_buffer_write(xfer.bid, p.as_ptr() as i32, p.len() as i32, 0) != 0
                || xfer_buffer_write(xfer.bid, nul.as_ptr() as i32, 1, p.len() as i32) != 0
        };
        if failed {
            return Err(Error::HostCallFailed);
        }
        let (len, _) = fs_request(FS_IPC_READLINK_REQ, p.len() as i32, cap, xfer.bid, xfer.b1)?;
        if len < 0 || len > cap {
            return Err(Error::BadResponse);
        }
        let take = (len as usize).min(buffer.len());
        if take > 0
            && unsafe { xfer_buffer_read(xfer.bid, buffer.as_mut_ptr() as i32, take as i32, 0) }
                != 0
        {
            return Err(Error::HostCallFailed);
        }
        Ok(take)
    }

    /// Removes a file. A refusal by the backend (missing file, directory,
    /// read-only mount) fails with `Error::Fs` and its code; the status word of
    /// a successful response is not inspected.
    pub fn unlink(path: &str) -> Result<(), Error> {
        let staged = stage_path(path)?;
        let _ = fs_request(
            FS_IPC_UNLINK_REQ,
            staged.path_len as i32,
            0,
            staged.xfer.bid,
            staged.xfer.b1,
        )?;
        Ok(())
    }

    /// Creates a directory. Reports failure the same way as `unlink`.
    pub fn mkdir(path: &str) -> Result<(), Error> {
        let staged = stage_path(path)?;
        let _ = fs_request(
            FS_IPC_MKDIR_REQ,
            staged.path_len as i32,
            0,
            staged.xfer.bid,
            staged.xfer.b1,
        )?;
        Ok(())
    }

    /// Removes a directory. Reports failure the same way as `unlink`.
    pub fn rmdir(path: &str) -> Result<(), Error> {
        let staged = stage_path(path)?;
        let _ = fs_request(
            FS_IPC_RMDIR_REQ,
            staged.path_len as i32,
            0,
            staged.xfer.bid,
            staged.xfer.b1,
        )?;
        Ok(())
    }

    /// Lists the current directory into `buffer` as a NUL-terminated text blob
    /// -- one line per entry, a directory's with a trailing '/' and a symbolic
    /// link's with a trailing "/@" -- and returns
    /// its length excluding the terminator.
    ///
    /// The listing is fetched chunk by chunk through one transfer buffer lent to
    /// the FS manager (FS_IPC_READDIR_REQ). A `buffer` too small is filled,
    /// terminated and returned truncated, possibly mid-line; the rest is not
    /// asked for.
    pub fn read_dir(buffer: &mut [u8]) -> Result<usize, Error> {
        if buffer.is_empty() {
            return Err(Error::NotAvailable);
        }
        let chunk_max = unsafe { xfer_buffer_size() };
        if chunk_max <= 0 {
            return Err(Error::NotAvailable);
        }
        let xfer = borrow_fs_buffer(chunk_max)?;
        let mut done = 0usize;
        let mut cursor = 0i32;
        loop {
            let r = fs_request_words(FS_IPC_READDIR_REQ, cursor, chunk_max, xfer.bid, xfer.b1)?;
            if r[1] < 0 || r[1] > chunk_max || r[3] < 0 {
                return Err(Error::BadResponse);
            }
            let take = (r[1] as usize).min(buffer.len() - 1 - done);
            if take > 0
                && unsafe {
                    xfer_buffer_read(
                        xfer.bid,
                        buffer.as_mut_ptr().add(done) as i32,
                        take as i32,
                        0,
                    )
                } != 0
            {
                return Err(Error::HostCallFailed);
            }
            done += take;
            if r[3] == 0 || done == buffer.len() - 1 {
                break;
            }
            cursor = r[3];
        }
        buffer[done] = 0;
        Ok(done)
    }
}

/// The completion-channel records both sides read and write in shared memory,
/// field for field as wasmos/chan.h declares them
/// (docs/architecture/33-completion-ports.md, "Records"). Little-endian, no
/// padding; the library itself is the C core (src/libsys/common/chan.c).
pub mod chan {
    /// The open descriptor's magic, 'CHAN' as a little-endian u32.
    pub const OPEN_MAGIC: u32 = 0x4E41_4843;
    pub const OPEN_VERSION: u16 = 1;
    pub const OPEN_BYTES: u16 = 80;
    /// The close record's and the close acknowledgement's opcode (token 0).
    pub const CLOSE: u32 = 0xFFFF_FFFF;
    /// `Request::result_target`.
    pub const RESULT_INLINE: u32 = 0;
    pub const RESULT_SLICE: u32 = 1;
    pub const RESULT_ATTACHED: u32 = 2;

    /// One submission record's header (`wasmos_chan_request_t`), followed in
    /// its ring record by `length` payload bytes.
    #[repr(C, packed)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct Request {
        pub token: u32,
        pub opcode: u32,
        pub length: u32,
        pub result_target: u32,
        pub result_max: u32,
        pub result_buffer_id: u32,
        pub result_offset: u32,
    }

    /// One completion slot's header (`wasmos_chan_completion_t`), followed in
    /// the slot by the channel's inline result bytes.
    #[repr(C, packed)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct Completion {
        pub token: u32,
        pub opcode: u32,
        pub status: i32,
        pub result_length: u32,
        pub reply: [u32; 4],
    }

    /// The open descriptor (`wasmos_chan_open_t`): the client fills the
    /// request half, the service the response half, `status` last.
    #[repr(C, packed)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct Open {
        pub magic: u32,
        pub version: u16,
        pub bytes: u16,
        pub protocol: u32,
        pub sq_buffer_id: u32,
        pub cq_buffer_id: u32,
        pub result_buffer_id: u32,
        pub sq_bytes: u32,
        pub cq_entries: u32,
        pub inline_bytes: u32,
        pub max_request: u32,
        pub result_bytes: u32,
        pub client_doorbell: u32,
        pub status: i32,
        pub service_doorbell: u32,
        pub limit_sq_bytes: u32,
        pub limit_cq_entries: u32,
        pub limit_inline_bytes: u32,
        pub limit_max_request: u32,
        pub limit_result_bytes: u32,
        pub limit_channels: u32,
    }

    const _: () = assert!(core::mem::size_of::<Request>() == 28);
    const _: () = assert!(core::mem::size_of::<Completion>() == 32);
    const _: () = assert!(core::mem::size_of::<Open>() == OPEN_BYTES as usize);

    /// The fs requests' SQ payloads (`wasmos_driver_abi.h`; doc 33 §"Request
    /// payloads"), one encoding for the client hop and the backend hop.
    ///
    /// OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME, SYMLINK, CHDIR, READLINK,
    /// READ_PATH (`wasmos_fs_path_req_t`): followed by `path_len` path bytes;
    /// RENAME and SYMLINK add a NUL and `second_len` bytes.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct FsPathReq {
        /// 0 < path_len < FSMGR_PATH_MAX; CHDIR: 0 names the root.
        pub path_len: u32,
        /// OPEN: O_*; STAT: FS_PATH_NOFOLLOW; else 0.
        pub flags: u32,
        /// RENAME, SYMLINK; else 0.
        pub second_len: u32,
        /// Client hop: 0. Backend hop, OPEN: the client's context.
        pub opener_context: u32,
    }

    /// READ, SEEK, CLOSE (`wasmos_fs_fd_req_t`). A READ's count is the
    /// request's `result_max`.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct FsFdReq {
        pub fd: u32,
        /// SEEK: FS_IPC_SEEK_REQ's arg1; else 0.
        pub arg1: u32,
        /// SEEK: FS_IPC_SEEK_REQ's arg2; else 0.
        pub arg2: u32,
        pub reserved: u32,
    }

    /// WRITE (`wasmos_fs_write_req_t`): followed by `length` bytes when
    /// `data_buffer_id` is 0.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct FsWriteReq {
        pub fd: u32,
        pub length: u32,
        /// 0: the bytes follow; else a buffer lent READ to the receiver.
        pub data_buffer_id: u32,
        pub data_offset: u32,
    }

    /// READDIR (`wasmos_fs_readdir_req_t`): client hop path_len 0 (the
    /// working directory); backend hop followed by the mount-relative path.
    #[repr(C)]
    #[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
    pub struct FsReaddirReq {
        pub cursor: u32,
        pub path_len: u32,
    }

    const _: () = assert!(core::mem::size_of::<FsPathReq>() == 16);
    const _: () = assert!(core::mem::size_of::<FsFdReq>() == 16);
    const _: () = assert!(core::mem::size_of::<FsWriteReq>() == 16);
    const _: () = assert!(core::mem::size_of::<FsReaddirReq>() == 8);
}
