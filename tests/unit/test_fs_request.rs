//! The FS request path of the Rust binding (src/libc/rust/wasmos.rs), run on
//! the build host against a fake fs-manager that stands in for the IPC and
//! transfer-buffer host calls it reaches.
//!
//! Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
//! `Error::BadResponse`, so a caller could not tell NOT_FOUND from NOT_DIR or a
//! protocol fault, and fs-manager's retryable answer failed the call at once.
//! The C binding (libc_fs_exchange, src/libc/src/unistd.c) retries
//! WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code
//! (docs/architecture/33-completion-ports.md, "Plain IPC"), and returns every
//! other packed code the error reply carries, WASMOS_ERR_FS_BUSY included,
//! without a retry; a reply carrying another request's id is a leftover and is
//! skipped.
//!
//! `fs::mkdir` is the request under test. `Scenario` selects the answers the
//! fake queues for each request on the caller's reply endpoint.
//!
//! The harness must run single-threaded (`--test-threads=1`): the binding keeps
//! its reply endpoint and request-id counter in statics, as a guest does.
#![allow(dead_code)]

#[path = "../../src/libc/rust/wasmos.rs"]
mod wasmos;

#[path = "../../abi/generated/rust/wasmos_status.rs"]
mod status;

use std::collections::VecDeque;
use std::sync::Mutex;

/// The guest entry point wasmos.rs calls from `wasmos_main`; unused here.
fn main(_args: &[&str]) -> i32 {
    0
}

const FS_ENDPOINT: i32 = 5;
const REPLY_ENDPOINT: i32 = 90;
const BUFFER_ID: i32 = 7;
const FS_IPC_RESP: i32 = 0x480;
const FS_IPC_ERROR: i32 = 0x4FF;

/// A message as the kernel writes it: eight words in `wasmos_ipc_message_t`
/// order (src/libc/include/wasmos/api.h), independent of the binding's struct,
/// so a binding that declares the fields in another order fails the cases.
const W_TYPE: usize = 0;
const W_REQUEST_ID: usize = 1;
const W_ARG0: usize = 2;
const W_SOURCE: usize = 6;
const W_DESTINATION: usize = 7;
/// `WASMOS_NOENT` (abi/errors.yaml).
const WASMOS_NOENT: i32 = -4;

#[derive(Clone, Copy, PartialEq)]
enum Scenario {
    NotFound,
    InflightTwice,
    StaleFirst,
    InflightAlways,
    BusyAlways,
}

struct Fake {
    queue: VecDeque<[i32; 8]>,
    scenario: Scenario,
    sends: u32,
    yields: u32,
}

static FAKE: Mutex<Fake> = Mutex::new(Fake {
    queue: VecDeque::new(),
    scenario: Scenario::NotFound,
    sends: 0,
    yields: 0,
});

fn reply(msg_type: i32, request_id: i32, arg0: i32) -> [i32; 8] {
    let mut m = [0; 8];
    m[W_TYPE] = msg_type;
    m[W_REQUEST_ID] = request_id;
    m[W_SOURCE] = FS_ENDPOINT;
    m[W_DESTINATION] = REPLY_ENDPOINT;
    m[W_ARG0] = arg0;
    m
}

#[no_mangle]
pub extern "C" fn fs_endpoint() -> i32 {
    FS_ENDPOINT
}

#[no_mangle]
pub extern "C" fn ipc_create_endpoint() -> i32 {
    REPLY_ENDPOINT
}

#[no_mangle]
pub extern "C" fn thread_yield() -> i32 {
    FAKE.lock().unwrap().yields += 1;
    0
}

#[no_mangle]
pub extern "C" fn xfer_buffer_size() -> i32 {
    4096
}

#[no_mangle]
pub extern "C" fn xfer_buffer_acquire(_minimum_size: i32) -> i32 {
    BUFFER_ID
}

#[no_mangle]
pub extern "C" fn xfer_buffer_borrow(grantee: i32, buffer_id: i32, _flags: i32) -> i32 {
    assert_eq!((grantee, buffer_id), (FS_ENDPOINT, BUFFER_ID));
    1
}

#[no_mangle]
pub extern "C" fn xfer_buffer_write(buffer_id: i32, _ptr: i32, _len: i32, _offset: i32) -> i32 {
    assert_eq!(buffer_id, BUFFER_ID);
    0
}

#[no_mangle]
pub extern "C" fn xfer_buffer_release(buffer_id: i32) -> i32 {
    assert_eq!(buffer_id, BUFFER_ID);
    0
}

#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn ipc_send(
    destination: i32,
    source: i32,
    _msg_type: i32,
    request_id: i32,
    _arg0: i32,
    _arg1: i32,
    _arg2: i32,
    _arg3: i32,
) -> i32 {
    assert_eq!((destination, source), (FS_ENDPOINT, REPLY_ENDPOINT));
    let mut f = FAKE.lock().unwrap();
    f.sends += 1;
    let sends = f.sends;
    match f.scenario {
        Scenario::NotFound => f.queue.push_back(reply(
            FS_IPC_ERROR,
            request_id,
            status::WASMOS_ERR_FS_NOT_FOUND,
        )),
        Scenario::InflightTwice if sends <= 2 => f.queue.push_back(reply(
            FS_IPC_ERROR,
            request_id,
            status::WASMOS_ERR_FS_CLIENT_INFLIGHT,
        )),
        Scenario::InflightTwice => f.queue.push_back(reply(FS_IPC_RESP, request_id, 0)),
        Scenario::StaleFirst => {
            f.queue.push_back(reply(
                FS_IPC_ERROR,
                request_id + 1000,
                status::WASMOS_ERR_FS_IO,
            ));
            f.queue.push_back(reply(FS_IPC_RESP, request_id, 0));
        }
        Scenario::InflightAlways => f.queue.push_back(reply(
            FS_IPC_ERROR,
            request_id,
            status::WASMOS_ERR_FS_CLIENT_INFLIGHT,
        )),
        Scenario::BusyAlways => {
            f.queue
                .push_back(reply(FS_IPC_ERROR, request_id, status::WASMOS_ERR_FS_BUSY))
        }
    }
    0
}

/// Copies the next queued message to `out`, as the kernel's blocking receive
/// does (abi/hostcalls.yaml); an empty queue is a receive error
/// (`WASMOS_NOENT`) rather than a block, so a request that keeps waiting fails
/// the case instead of hanging it.
#[no_mangle]
pub extern "C" fn ipc_recv_messages(endpoint: i32, out: *mut [i32; 8], len: i32) -> i32 {
    assert_eq!(endpoint, REPLY_ENDPOINT);
    assert!(len >= 32);
    match FAKE.lock().unwrap().queue.pop_front() {
        Some(m) => {
            unsafe { out.write(m) };
            1
        }
        None => WASMOS_NOENT,
    }
}

/// The binding's non-blocking receive; the FS path under test never calls it.
#[no_mangle]
pub extern "C" fn ipc_try_recv_messages(_endpoint: i32, _out: *mut [i32; 8], _len: i32) -> i32 {
    0
}

fn reset(scenario: Scenario) {
    let mut f = FAKE.lock().unwrap();
    f.queue.clear();
    f.scenario = scenario;
    f.sends = 0;
    f.yields = 0;
}

fn counts() -> (u32, u32, usize) {
    let f = FAKE.lock().unwrap();
    (f.sends, f.yields, f.queue.len())
}

#[test]
fn an_error_reply_carries_its_code() {
    reset(Scenario::NotFound);
    assert_eq!(
        wasmos::fs::mkdir("/a"),
        Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_NOT_FOUND))
    );
    assert_eq!(counts().0, 1);
}

#[test]
fn client_inflight_is_retried_until_the_request_is_answered() {
    reset(Scenario::InflightTwice);
    assert_eq!(wasmos::fs::mkdir("/a"), Ok(()));
    let (sends, yields, _) = counts();
    assert_eq!(sends, 3);
    assert!(yields >= 2);
}

#[test]
fn a_reply_for_another_request_is_skipped() {
    reset(Scenario::StaleFirst);
    assert_eq!(wasmos::fs::mkdir("/a"), Ok(()));
    let (sends, _, left) = counts();
    assert_eq!((sends, left), (1, 0));
}

#[test]
fn client_inflight_that_never_clears_ends_as_client_inflight() {
    reset(Scenario::InflightAlways);
    assert_eq!(
        wasmos::fs::mkdir("/a"),
        Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_CLIENT_INFLIGHT))
    );
    let (sends, yields, _) = counts();
    assert_eq!((sends, yields), (256, 255));
}

#[test]
fn busy_is_final() {
    reset(Scenario::BusyAlways);
    assert_eq!(
        wasmos::fs::mkdir("/a"),
        Err(wasmos::Error::Fs(status::WASMOS_ERR_FS_BUSY))
    );
    let (sends, yields, _) = counts();
    assert_eq!((sends, yields), (1, 0));
}
