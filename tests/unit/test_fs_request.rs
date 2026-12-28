//! The synchronous filesystem calls of the Rust binding (`wasmos::fs`,
//! src/libc/rust/wasmos.rs) on the build host, over the libsys fs layer's
//! synchronous fs client (src/libsys/wasm/fs_wasm.c) and the stub fs-manager
//! of tests/unit/fs_chan_host.c on chan_sim's simulated kernel, linked in as
//! C objects (tests/unit/BUILD.py). The stub serves OPEN, READ, WRITE, CLOSE
//! and STAT over an in-memory file table and answers any other request as a
//! case scripts it (`fsh_answer_next`); it holds its message queue full.
//!
//! Each case runs in a child process: the synchronous fs client (its endpoint,
//! its loop and the loop's channel) lives as long as the process does, and the
//! stub's kernel is reset per case.
//!
//! Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
//! `Error::BadResponse`, so a caller could not tell NOT_FOUND from NOT_DIR or a
//! protocol fault. A refused request fails with `Error::Fs` and the packed code
//! its completion carried; `WASMOS_ERR_FS_BUSY` is final.
//!
//! Regression: #1062 -- the binding sent each request as a message into
//! fs-manager's IPC queue, and a full queue refused it. Every call goes over
//! the synchronous fs loop's channel (docs/architecture/33-completion-ports.md,
//! "First User: fs-manager"): nothing reaches the full queue, and nothing is
//! yielded for.
#![allow(dead_code)]

#[path = "../../src/libc/rust/wasmos.rs"]
mod wasmos;

#[path = "../../abi/generated/rust/wasmos_status.rs"]
mod status;

use std::ffi::CString;
use wasmos::chan::{FsFdReq, FsPathReq, FsReaddirReq};

/// The guest entry point wasmos.rs calls from `wasmos_main`; unused here.
fn main(_args: &[&str]) -> i32 {
    0
}

const FS_IPC_READ_REQ: u32 = 0x401;
const FS_IPC_STAT_REQ: u32 = 0x403;
const FS_IPC_SEEK_REQ: u32 = 0x405;
const FS_IPC_MKDIR_REQ: u32 = 0x408;
const FS_IPC_READDIR_REQ: u32 = 0x410;
const FS_IPC_SYMLINK_REQ: u32 = 0x416;
const FS_IPC_READLINK_REQ: u32 = 0x417;
const FS_PATH_NOFOLLOW: u32 = 0x20000;

/// `fsh_file_t` (tests/unit/fs_chan_host.h).
#[repr(C)]
struct FshFile {
    name: [u8; 64],
    data: *mut u8,
    size: u32,
    live: i32,
}

unsafe extern "C" {
    fn fsh_reset();
    fn fsh_endpoint() -> u32;
    fn fsh_file_set(name: *const i8, data: *const u8, size: u32);
    fn fsh_file(name: *const i8) -> *const FshFile;
    fn fsh_fail_next(status: i32);
    fn fsh_end_on_request();
    fn fsh_answer_next(r0: u32, r1: u32, r2: u32, r3: u32, result: *const u8, length: u32);
    static g_fsh_plain_sends: i32;
    static g_fsh_yields: i32;
    static g_fsh_requests: i32;
    static g_fsh_last_opcode: u32;
    static g_fsh_last_length: u32;
    static g_fsh_last_result_max: u32;
    static g_fsh_last_payload: [u8; 4096];

    fn fork() -> i32;
    fn waitpid(pid: i32, status: *mut i32, options: i32) -> i32;
    fn _exit(code: i32) -> !;
}

/// The binding's `fs_endpoint` host call: the stub's endpoint.
#[no_mangle]
pub extern "C" fn fs_endpoint() -> i32 {
    unsafe { fsh_endpoint() as i32 }
}

/// Run `case` in a child process on a fresh stub; the case passes when the
/// child exits 0, i.e. no assertion in it failed.
fn in_child(case: fn()) {
    let pid = unsafe { fork() };
    assert!(pid >= 0, "fork");
    if pid == 0 {
        let ok = std::panic::catch_unwind(|| {
            unsafe { fsh_reset() };
            case();
        })
        .is_ok();
        unsafe { _exit(if ok { 0 } else { 1 }) };
    }
    let mut status = -1;
    assert_eq!(unsafe { waitpid(pid, &mut status, 0) }, pid);
    assert_eq!(status, 0, "the case's child failed");
}

fn set_file(name: &str, data: &[u8]) {
    let n = CString::new(name).unwrap();
    unsafe { fsh_file_set(n.as_ptr(), data.as_ptr(), data.len() as u32) };
}

fn file(name: &str) -> Vec<u8> {
    let n = CString::new(name).unwrap();
    let f = unsafe { fsh_file(n.as_ptr()) };
    assert!(!f.is_null(), "the file exists");
    unsafe { std::slice::from_raw_parts((*f).data, (*f).size as usize).to_vec() }
}

fn last_payload() -> Vec<u8> {
    unsafe { g_fsh_last_payload[..g_fsh_last_length as usize].to_vec() }
}

fn bytes_of<T>(record: &T) -> Vec<u8> {
    unsafe {
        std::slice::from_raw_parts(record as *const T as *const u8, std::mem::size_of::<T>())
            .to_vec()
    }
}

fn pattern(n: usize) -> Vec<u8> {
    (0..n).map(|i| (i * 7 + (i >> 8)) as u8).collect()
}

fn nothing_reached_the_queue() {
    unsafe {
        assert_eq!(
            g_fsh_plain_sends, 0,
            "nothing went to fs-manager's full queue"
        );
        assert_eq!(g_fsh_yields, 0, "nothing was yielded for");
    }
}

#[test]
fn an_error_completion_carries_its_code() {
    in_child(|| {
        unsafe { fsh_fail_next(status::WASMOS_ERR_FS_NOT_FOUND) };
        assert_eq!(
            wasmos::fs::mkdir("/a"),
            Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_NOT_FOUND))
        );
        let mut want = bytes_of(&FsPathReq {
            path_len: 2,
            ..Default::default()
        });
        want.extend_from_slice(b"/a");
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_MKDIR_REQ);
        assert_eq!(last_payload(), want);
        nothing_reached_the_queue();
    });
}

#[test]
fn busy_is_final() {
    in_child(|| {
        unsafe { fsh_fail_next(status::WASMOS_ERR_FS_BUSY) };
        assert_eq!(
            wasmos::fs::mkdir("/a"),
            Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_BUSY))
        );
        assert_eq!(unsafe { g_fsh_requests }, 1, "the request went once");
        nothing_reached_the_queue();
    });
}

#[test]
fn files_are_written_and_read_over_the_channel() {
    in_child(|| {
        // A small write rides in its request, a large one goes through the
        // synchronous loop's write buffer.
        let content = pattern(150 * 1024);
        let out = wasmos::fs::create("/out").expect("the create completes");
        assert_eq!(out.write(&content[..100]), Ok(100));
        assert_eq!(out.write(&content[100..]), Ok(content.len() - 100));
        assert_eq!(out.close(), Ok(()));
        assert_eq!(file("/out"), content);

        // Reads inline, from a slice of the result buffer, and through the
        // read buffer, each continuing where the last stopped.
        let f = wasmos::fs::open_read("/out").expect("the open completes");
        let mut got = vec![0u8; content.len() + 1];
        assert_eq!(f.read(&mut got[..200]), Ok(200));
        assert_eq!(f.read(&mut got[200..3200]), Ok(3000));
        assert_eq!(f.read(&mut got[3200..]), Ok(content.len() - 3200));
        assert_eq!(&got[..content.len()], &content[..]);
        assert_eq!(f.read(&mut got), Ok(0), "then the end of the file");
        assert_eq!(f.close(), Ok(()));

        let st = wasmos::fs::stat("/out").expect("the stat completes");
        assert_eq!(st.size as usize, content.len());
        assert_eq!(st.mode, wasmos::S_IFREG);
        assert_eq!(
            wasmos::fs::stat("/missing"),
            Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_NOT_FOUND))
        );
        nothing_reached_the_queue();
    });
}

#[test]
fn a_read_asks_for_what_its_buffer_holds() {
    in_child(|| {
        set_file("/data", &pattern(10));
        let f = wasmos::fs::open_read("/data").expect("the open completes");
        let mut got = [0u8; 64];
        assert_eq!(f.read(&mut got), Ok(10), "a short count ends the read");
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_READ_REQ);
        assert_eq!(unsafe { g_fsh_last_result_max }, 64);
        nothing_reached_the_queue();
    });
}

#[test]
fn seek_reports_the_new_position() {
    in_child(|| {
        set_file("/data", &pattern(64));
        let f = wasmos::fs::open_read("/data").expect("the open completes");
        unsafe { fsh_answer_next(42, 0, 0, 0, std::ptr::null(), 0) };
        assert_eq!(f.seek(10, wasmos::SEEK_CUR), Ok(42));
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_SEEK_REQ);
        let sent = last_payload();
        let fd = u32::from_le_bytes(sent[..4].try_into().unwrap());
        assert_eq!(
            sent,
            bytes_of(&FsFdReq {
                fd,
                arg1: 10,
                arg2: wasmos::SEEK_CUR as u32,
                reserved: 0
            })
        );
    });
}

#[test]
fn symlink_and_lstat_carry_their_records() {
    in_child(|| {
        unsafe { fsh_answer_next(0, 0, 0, 0, std::ptr::null(), 0) };
        assert_eq!(wasmos::fs::symlink("/target", "/l"), Ok(()));
        let mut want = bytes_of(&FsPathReq {
            path_len: 2,
            second_len: 7,
            ..Default::default()
        });
        want.extend_from_slice(b"/l\0/target");
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_SYMLINK_REQ);
        assert_eq!(last_payload(), want);

        unsafe { fsh_answer_next(7, wasmos::S_IFLNK | 0o777, 0, 0, std::ptr::null(), 0) };
        assert_eq!(
            wasmos::fs::lstat("/l"),
            Ok(wasmos::fs::Stat {
                size: 7,
                mode: wasmos::S_IFLNK
            })
        );
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_STAT_REQ);
        let sent = last_payload();
        assert_eq!(
            u32::from_le_bytes(sent[4..8].try_into().unwrap()),
            FS_PATH_NOFOLLOW
        );
    });
}

#[test]
fn read_link_truncates_a_long_target() {
    in_child(|| {
        unsafe { fsh_answer_next(7, 0, 0, 0, b"/target".as_ptr(), 7) };
        let mut got = [0u8; 4];
        assert_eq!(wasmos::fs::read_link("/l", &mut got), Ok(4));
        assert_eq!(&got, b"/tar");
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_READLINK_REQ);
        assert_eq!(
            unsafe { g_fsh_last_result_max },
            1024,
            "the whole target is asked for"
        );
    });
}

#[test]
fn read_dir_follows_the_cursor() {
    in_child(|| {
        unsafe {
            fsh_answer_next(0, 7, 2, 9, b"a\nbin/\n".as_ptr(), 7);
            fsh_answer_next(0, 4, 1, 0, b"c/@\n".as_ptr(), 4);
        }
        let mut listing = [0xFFu8; 64];
        assert_eq!(wasmos::fs::read_dir(&mut listing), Ok(11));
        assert_eq!(&listing[..12], b"a\nbin/\nc/@\n\0");
        assert_eq!(unsafe { g_fsh_last_opcode }, FS_IPC_READDIR_REQ);
        assert_eq!(
            last_payload(),
            bytes_of(&FsReaddirReq {
                cursor: 9,
                path_len: 0
            })
        );
        assert_eq!(unsafe { g_fsh_last_result_max }, 63 - 7);
    });
}

/// A listing longer than the buffer keeps the whole lines that fit: the
/// backend refuses the chunk that takes not even the next line
/// FS_SPAN_TOO_SMALL (wasmos/fs_listing.h), which ends the listing; a buffer
/// that takes no line is the refusal.
#[test]
fn read_dir_longer_than_the_buffer_keeps_what_fits() {
    in_child(|| {
        set_file("alpha", b"");
        set_file("bravo", b"");
        set_file("charlie", b"");
        let mut listing = [0xFFu8; 16];
        assert_eq!(wasmos::fs::read_dir(&mut listing), Ok(12));
        assert_eq!(&listing[..13], b"alpha\nbravo\n\0");
        let mut all = [0u8; 64];
        assert_eq!(wasmos::fs::read_dir(&mut all), Ok(20));
        let mut tiny = [0u8; 4];
        assert!(wasmos::fs::read_dir(&mut tiny).is_err());
    });
}

#[test]
fn an_fs_manager_that_ends_fails_the_call_peer_gone() {
    in_child(|| {
        unsafe { fsh_end_on_request() };
        assert_eq!(
            wasmos::fs::stat("/data"),
            Err(wasmos::Error::Fs(status::WASMOS_PEER_GONE))
        );
    });
}
