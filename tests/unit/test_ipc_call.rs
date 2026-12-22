//! `ipc::call` in the Rust binding (src/libc/rust/wasmos.rs), run on the build
//! host against a fake kernel mailbox that stands in for the IPC host calls
//! it reaches.
//!
//! Regression: 2026-11-26-lang-ipc-call-match -- `call` returned the first
//! message that arrived on the context's managed reply endpoint without
//! checking its request id or source, so a stale reply, or a message with the
//! right id from another endpoint, was handed back as the answer to the
//! request just sent. The C helper (`wasmos_ipc_call`) accepts only a message
//! carrying the request's id AND sent from the endpoint the request went to.
//!
//! The fake server on SERVER answers every request on the caller's reply
//! endpoint with `arg0 + 1`. `arg1` selects what it queues AHEAD of that
//! answer: nothing, a stale reply (another request id), or an impostor (this
//! request id, another source). Every case also checks that `call` consumed the
//! queue, so a message it skipped is not left for the next call.
//!
//! Regression: 2026-11-26-lang-ipc-call-hangup -- `call` never registered
//! `ipc_peer_await` before sending and never recognised `WASMOS_IPC_HANGUP`, so
//! a server that died before answering left the caller blocked forever: the
//! kernel owes a hangup only to an endpoint the server had sent to, or to one
//! that registered an await (docs/architecture/09-process-and-ipc.md, "Peer
//! Hangup"). The fake's `ipc_peer_await` records the registration and refuses
//! DEAD, an endpoint with no owner, with `WASMOS_NOENT`; HANGUP_INSTEAD has the
//! server queue a hangup naming itself in place of an answer.
//!
//! The harness must run single-threaded (`--test-threads=1`): the binding keeps
//! its reply endpoint and request-id counter in statics, as a guest does.
#![allow(dead_code)]

#[path = "../../src/libc/rust/wasmos.rs"]
mod wasmos;

use std::collections::VecDeque;
use std::sync::Mutex;

/// The guest entry point wasmos.rs calls from `wasmos_main`; unused here.
fn main(_args: &[&str]) -> i32 {
    0
}

const SERVER: i32 = 5;
const IMPOSTOR: i32 = 6;
const REPLY_ENDPOINT: i32 = 90;
const SCENARIO_CLEAN: i32 = 0;
const SCENARIO_STALE_FIRST: i32 = 1;
const SCENARIO_IMPOSTOR_FIRST: i32 = 2;
const SCENARIO_HANGUP_INSTEAD: i32 = 3;
const DEAD: i32 = 7;
const WASMOS_NOENT: i32 = -4;
const WASMOS_IPC_HANGUP: i32 = 0xFF03;

/// A message as the kernel writes it: eight words in `wasmos_ipc_message_t`
/// order (src/libc/include/wasmos/api.h), independent of the binding's struct,
/// so a binding that declares the fields in another order fails the cases.
#[derive(Clone, Copy, Default)]
struct Message {
    fields: [i32; 8],
}

const W_TYPE: usize = 0;
const W_REQUEST_ID: usize = 1;
const W_ARG0: usize = 2;
const W_ARG1: usize = 3;
const W_SOURCE: usize = 6;
const W_DESTINATION: usize = 7;

struct Mailbox {
    queue: VecDeque<Message>,
    /// Receive host calls made, blocking and non-blocking.
    receives: u32,
    /// The endpoint the last `ipc_peer_await` on the reply endpoint named.
    awaited: i32,
    sends: u32,
    sends_unawaited: u32,
}

static MAILBOX: Mutex<Mailbox> = Mutex::new(Mailbox {
    queue: VecDeque::new(),
    receives: 0,
    awaited: -1,
    sends: 0,
    sends_unawaited: 0,
});

#[no_mangle]
pub extern "C" fn ipc_peer_await(waiter: i32, awaited: i32) -> i32 {
    assert_eq!(waiter, REPLY_ENDPOINT);
    if awaited == DEAD {
        return WASMOS_NOENT;
    }
    MAILBOX.lock().unwrap().awaited = awaited;
    0
}

fn message(msg_type: i32, request_id: i32, source: i32, arg0: i32) -> Message {
    let mut m = Message::default();
    m.fields[W_TYPE] = msg_type;
    m.fields[W_REQUEST_ID] = request_id;
    m.fields[W_SOURCE] = source;
    m.fields[W_DESTINATION] = REPLY_ENDPOINT;
    m.fields[W_ARG0] = arg0;
    m
}

#[no_mangle]
pub extern "C" fn ipc_create_endpoint() -> i32 {
    REPLY_ENDPOINT
}

#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn ipc_send(
    destination: i32,
    source: i32,
    msg_type: i32,
    request_id: i32,
    arg0: i32,
    arg1: i32,
    _arg2: i32,
    _arg3: i32,
) -> i32 {
    assert_eq!(source, REPLY_ENDPOINT);
    let mut mb = MAILBOX.lock().unwrap();
    mb.sends += 1;
    if mb.awaited != destination {
        mb.sends_unawaited += 1;
    }
    if destination != SERVER {
        return 0;
    }
    if arg1 == SCENARIO_HANGUP_INSTEAD {
        let mut hangup = message(WASMOS_IPC_HANGUP, 0, -1, SERVER);
        hangup.fields[W_ARG1] = 42;
        mb.queue.push_back(hangup);
        return 0;
    }
    match arg1 {
        SCENARIO_STALE_FIRST => {
            mb.queue
                .push_back(message(msg_type, request_id + 1000, SERVER, -1))
        }
        SCENARIO_IMPOSTOR_FIRST => mb
            .queue
            .push_back(message(msg_type, request_id, IMPOSTOR, -1)),
        _ => {}
    }
    mb.queue
        .push_back(message(msg_type, request_id, SERVER, arg0 + 1));
    0
}

/// Copies up to len / 32 queued messages to `out` in queue order, as the
/// kernel's receive does (abi/hostcalls.yaml).
fn take(endpoint: i32, out: *mut [i32; 8], len: i32) -> i32 {
    assert_eq!(endpoint, REPLY_ENDPOINT);
    assert!(len > 0 && len % 32 == 0);
    let mut mb = MAILBOX.lock().unwrap();
    mb.receives += 1;
    let mut n = 0;
    while n < (len / 32) as usize {
        let Some(m) = mb.queue.pop_front() else { break };
        unsafe { out.add(n).write(m.fields) };
        n += 1;
    }
    n as i32
}

/// An empty queue is a receive error (`WASMOS_NOENT`) rather than a block, so
/// a `call` that keeps waiting fails the case instead of hanging it.
#[no_mangle]
pub extern "C" fn ipc_recv_messages(endpoint: i32, out: *mut [i32; 8], len: i32) -> i32 {
    match take(endpoint, out, len) {
        0 => WASMOS_NOENT,
        n => n,
    }
}

#[no_mangle]
pub extern "C" fn ipc_try_recv_messages(endpoint: i32, out: *mut [i32; 8], len: i32) -> i32 {
    take(endpoint, out, len)
}

fn reset() {
    let mut mb = MAILBOX.lock().unwrap();
    mb.queue.clear();
    mb.receives = 0;
    mb.awaited = -1;
    mb.sends = 0;
    mb.sends_unawaited = 0;
}

fn queue_len() -> usize {
    MAILBOX.lock().unwrap().queue.len()
}

fn call(arg0: i32, scenario: i32) -> wasmos::ipc::Reply {
    match wasmos::ipc::call(SERVER, 0x10, arg0, scenario, 0, 0) {
        Ok(reply) => reply,
        Err(_) => panic!("call failed: the answer never matched"),
    }
}

#[test]
fn a_clean_reply_is_returned() {
    reset();
    let reply = call(41, SCENARIO_CLEAN);
    assert_eq!(reply.arg0, 42);
    assert_eq!(reply.source, SERVER);
    assert_eq!(queue_len(), 0);
}

#[test]
fn a_stale_reply_queued_ahead_is_skipped() {
    reset();
    let reply = call(10, SCENARIO_STALE_FIRST);
    assert_eq!(reply.arg0, 11, "the stale reply was returned as the answer");
    assert_eq!(queue_len(), 0);
}

#[test]
fn a_reply_from_another_endpoint_is_skipped() {
    reset();
    let reply = call(20, SCENARIO_IMPOSTOR_FIRST);
    assert_eq!(
        reply.arg0, 21,
        "a message from another endpoint was returned"
    );
    assert_eq!(reply.source, SERVER);
    assert_eq!(queue_len(), 0);
}

#[test]
fn consecutive_calls_each_get_their_own_reply() {
    reset();
    let first = call(1, SCENARIO_STALE_FIRST);
    let second = call(2, SCENARIO_IMPOSTOR_FIRST);
    assert_eq!(first.arg0, 2);
    assert_eq!(second.arg0, 3);
    assert_ne!(first.request_id, second.request_id);
    assert_eq!(queue_len(), 0);
}

#[test]
fn the_server_is_awaited_before_the_request_goes_out() {
    reset();
    let _ = call(1, SCENARIO_CLEAN);
    let mb = MAILBOX.lock().unwrap();
    assert_eq!(mb.sends, 1);
    assert_eq!(
        mb.sends_unawaited, 0,
        "the request went out before an await"
    );
}

#[test]
fn a_hangup_naming_the_server_ends_the_call() {
    reset();
    let result = wasmos::ipc::call(SERVER, 0x10, 1, SCENARIO_HANGUP_INSTEAD, 0, 0);
    assert!(
        matches!(result, Err(wasmos::Error::PeerGone)),
        "the server's hangup was not reported as PeerGone"
    );
    assert_eq!(queue_len(), 0);
}

#[test]
fn a_server_with_no_owner_is_refused_before_sending() {
    reset();
    let result = wasmos::ipc::call(DEAD, 0x10, 1, SCENARIO_CLEAN, 0, 0);
    assert!(
        matches!(result, Err(wasmos::Error::PeerGone)),
        "a call to an endpoint with no owner was not refused as PeerGone"
    );
    assert_eq!(
        MAILBOX.lock().unwrap().sends,
        0,
        "the request was sent anyway"
    );
}

// #671: a message costs one receive host call, not one per field.

fn receives() -> u32 {
    MAILBOX.lock().unwrap().receives
}

#[test]
fn call_receives_each_message_with_one_host_call() {
    reset();
    let _ = call(10, SCENARIO_STALE_FIRST);
    assert_eq!(receives(), 2);
}

#[test]
fn try_recv_batch_takes_queued_messages_in_order_and_stops_when_empty() {
    reset();
    {
        let mut mb = MAILBOX.lock().unwrap();
        for (rid, arg0) in [(1, 100), (2, 200), (3, 300)] {
            mb.queue.push_back(message(0x20, rid, SERVER, arg0));
        }
    }
    let mut out = [wasmos::ipc::Reply::default(); 2];
    assert_eq!(
        wasmos::ipc::try_recv_batch(REPLY_ENDPOINT, &mut out).ok(),
        Some(2)
    );
    assert_eq!((out[0].arg0, out[1].arg0), (100, 200));
    assert_eq!(
        wasmos::ipc::try_recv_batch(REPLY_ENDPOINT, &mut out).ok(),
        Some(1)
    );
    assert_eq!(out[0].arg0, 300);
    assert_eq!(
        (out[0].source, out[0].destination),
        (SERVER, REPLY_ENDPOINT)
    );
    assert_eq!(
        wasmos::ipc::try_recv_batch(REPLY_ENDPOINT, &mut out).ok(),
        Some(0)
    );
    assert_eq!(receives(), 3);
}

#[test]
fn try_recv_is_none_on_an_empty_queue() {
    reset();
    assert!(matches!(wasmos::ipc::try_recv(REPLY_ENDPOINT), Ok(None)));
    MAILBOX
        .lock()
        .unwrap()
        .queue
        .push_back(message(0x20, 4, SERVER, 7));
    let message = match wasmos::ipc::try_recv(REPLY_ENDPOINT) {
        Ok(Some(m)) => m,
        _ => panic!("the queued message was not received"),
    };
    assert_eq!((message.request_id, message.arg0), (4, 7));
}

#[test]
fn an_empty_batch_is_refused_without_a_host_call() {
    reset();
    let mut none: [wasmos::ipc::Reply; 0] = [];
    assert!(matches!(
        wasmos::ipc::recv_batch(REPLY_ENDPOINT, &mut none),
        Err(wasmos::Error::InvalidArgument)
    ));
    assert!(matches!(
        wasmos::ipc::try_recv_batch(REPLY_ENDPOINT, &mut none),
        Err(wasmos::Error::InvalidArgument)
    ));
    assert_eq!(receives(), 0);
}
