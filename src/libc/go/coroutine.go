package main

import "unsafe"

// These types are caller-owned wasm32 ABI records for the shared C coroutine
// implementation. Keep their storage in uint32 words: C accesses them through
// pointers and therefore requires four-byte alignment.
//
// The word counts are the sizeof() of the C structs on wasm32 and MUST match
// exactly: C writes through these pointers, so a count that is too small is
// heap corruption, not a compile error. Unlike the Rust and Zig bindings, which
// declare real fields and let the compiler compute the layout, these are opaque
// blobs that nothing checks at the language level -- so they are pinned by
// tests/unit/test_go_abi_sizes.c, which fails the build if a C struct moves.
// What each record is:
//
//	Runtime      the cooperative scheduler: a queue of runnable coroutines and a
//	             queue of continuations whose source future has settled; nothing
//	             runs until Run or RunBudget is called
//	Future       the observing half of a one-shot result, settled exactly once by
//	             the Promise bound to it through Init
//	Promise      the settling half of a future; whoever holds it decides the
//	             outcome, once
//	Coroutine    one stackless task plus its completion future; Start overwrites
//	             the whole record, so it is reusable once the run is dead
//	Continuation the registration record for one Then callback, carrying the
//	             child future that callback settles; it must stay live until the
//	             callback runs and cannot hold two live registrations
//	FutureGroup  several futures combined into one; see Race and All
//	EventLoop    the IPC demultiplexer: one receive endpoint, a table of
//	             in-flight requests keyed by request id and the endpoint
//	             each went to, and a table of per-message-type handlers, plus
//	             its doorbells, timers, hangup hooks and pre-park hooks
//	Timer        a one-shot timer armed with EventLoop.AddTimer; linked into
//	             the loop while armed, so it must stay live until it expires
//	HangupHook   a callback run for every hangup the loop delivers
//	ParkHook     a callback run immediately before every park of the loop,
//	             ahead of the park's bound; it may remove itself, never
//	             another hook
//	IPCFuture    one in-flight request as a future; Init re-arms it, Send refuses
//	             while the previous round trip is live, and the reply is copied
//	             into the record before the future settles
//	FSRequest    one request of the libsys fs layer (wasmos/libsys.h "The
//	             libsys fs layer"), sent on the fs channel of its event loop:
//	             it resolves once the request completes with status 0, its
//	             reply words kept in the record, and rejects with the
//	             completion's packed code or the channel's; the record, a
//	             read's destination and a write's source stay live until it
//	             settles
type Runtime struct{ storage [6]uint32 }
type Future struct{ storage [6]uint32 }
type Promise struct{ storage [1]uint32 }
type Coroutine struct{ storage [14]uint32 }
type Continuation struct{ storage [15]uint32 }
type FutureGroup struct{ storage [14]uint32 }
type EventLoop struct{ storage [187]uint32 }
type Timer struct{ storage [5]uint32 }
type HangupHook struct{ storage [3]uint32 }
type ParkHook struct{ storage [3]uint32 }
type IPCFuture struct{ storage [20]uint32 }
type FSRequest struct{ storage [28]uint32 }

// AsyncFSOperation owns the ABI operation, continuation records, and path
// storage needed by one typed filesystem thenable.
//
// IPCFutureReply, declared just below it, is one IPC message in the layout the C
// event loop uses (wasmos_ipc_message_t), the layout of IPCReply in wasmos.go.
type AsyncFSOperation struct {
	operation    FSRequest
	future       *Future
	continuation Continuation
	adopt        Continuation
	reply        IPCFutureReply
	path         [256]byte
	staging      [256]byte
}
type IPCFutureReply struct {
	Type, RequestID, Arg0, Arg1, Arg2, Arg3, Source, Destination int32
}

// Task return values and the await sentinel.
//
// TaskComplete publishes the value written to the resume out-parameter as the
// coroutine's result. TaskYielded asks to be resumed again, either from the
// ready queue or when the future the task parked on settles; any other return is
// taken as a failure status and rejects the completion future, so it must be
// negative. AwaitPending is what Future.Await returns after parking the caller,
// and deliberately shares TaskYielded's value so a resume function can return it
// straight through.
const (
	TaskComplete int32 = 0
	TaskYielded  int32 = 1
	AwaitPending int32 = 1
)

// A task or continuation callback is a wasm function-table address. Export a
// Go callback with TinyGo and pass its table address when callback support is
// needed; Go has no portable representation for a C function pointer.
//
// IPCReplyStatus is such an address for a reply validator: it returns 0 to
// resolve the IPCFuture or a negative status to reject it, and runs while the
// loop dispatches the reply, before the future settles.
//
// The three func types below are ordinary Go closures, dispatched through the C
// trampoline by ThenGo/ThenFlatGo rather than passed as addresses:
//
//	FutureSuccess runs for a resolved future and returns the child's value plus
//	              a status -- 0 resolves the child, a negative status rejects it
//	FutureError   runs for a rejected future and returns the value plus the
//	              status to propagate; returning 0 resolves the child instead
//	FutureChain   runs for a resolved future and returns the next future, whose
//	              eventual result the child adopts; nil rejects it with -1
type Callback uintptr
type IPCReplyStatus Callback
type FutureSuccess func(value uintptr) (uintptr, int32)
type FutureError func(status int32) (uintptr, int32)
type FutureChain func(value uintptr) *Future

const goFutureCallbackMax = 32

var goFutureSuccess [goFutureCallbackMax]FutureSuccess
var goFutureError [goFutureCallbackMax]FutureError
var goFutureChain [goFutureCallbackMax]FutureChain
var goAsyncAppStart func() *Future
var goAsyncAppCompletion *Future
var goAsyncAppStarted bool

// Every bodyless func below is a C function, declared with //export: TinyGo
// gives such a declaration the C signature and the C symbol name, which binds
// to the service runtime compiled into the module or, for a main module that
// loads libc.wlp, to the library's export of that signature
// (docs/architecture/41-dynamic-libraries.md). A //go:linkname declaration
// instead carries TinyGo's extra context parameter, which no C definition has.

//export wasmos_wasm_runtime_init
func wasmRuntimeInit(*Runtime)

//export wasmos_async_start
func wasmAsyncStart(*Runtime, *Coroutine, Callback, unsafe.Pointer) *Future

//export wasmos_wasm_coroutine_run
func wasmCoroutineRun(*Runtime) int32

//export wasmos_wasm_coroutine_run_budget
func wasmCoroutineRunBudget(*Runtime, uintptr) int32

//export wasmos_wasm_coroutine_join
func wasmCoroutineJoin(*Coroutine, *int32) int32

//export wasmos_future_init
func wasmFutureInit(*Future, *Promise)

//export wasmos_future_poll
func wasmFuturePoll(*Future, *int32, *uintptr) bool

//export wasmos_future_await
func wasmFutureAwait(*Future, *uintptr) int32

//export wasmos_promise_resolve
func wasmPromiseResolve(*Promise, uintptr) bool

//export wasmos_promise_reject
func wasmPromiseReject(*Promise, int32) bool

//export wasmos_future_then
func wasmFutureThen(*Runtime, *Future, *Continuation, Callback, Callback, unsafe.Pointer) *Future

//export wasmos_future_race
func wasmFutureRace(*Runtime, *FutureGroup, unsafe.Pointer, uintptr, *Continuation) *Future

//export wasmos_future_all
func wasmFutureAll(*Runtime, *FutureGroup, unsafe.Pointer, uintptr, *uintptr, *Continuation) *Future

//export wasmos_sys_wasm_event_loop_init
func wasmEventLoopInit(*EventLoop, int32, int32)

//export wasmos_sys_wasm_event_loop_poll
func wasmEventLoopPoll(*EventLoop, int32) int32

//export wasmos_sys_wasm_event_loop_drain
func wasmEventLoopDrain(*EventLoop, int32) int32

//export wasmos_sys_wasm_event_loop_add_endpoint
func wasmEventLoopAddEndpoint(*EventLoop, int32) int32

//export wasmos_sys_wasm_event_loop_add_doorbell
func wasmEventLoopAddDoorbell(*EventLoop, int32, Callback, unsafe.Pointer) int32

//export wasmos_sys_wasm_event_loop_add_timer
func wasmEventLoopAddTimer(*EventLoop, *Timer, int32, Callback, unsafe.Pointer) int32

//export wasmos_sys_wasm_event_loop_cancel_timer
func wasmEventLoopCancelTimer(*EventLoop, *Timer)

//export wasmos_sys_wasm_event_loop_add_hangup_hook
func wasmEventLoopAddHangupHook(*EventLoop, *HangupHook) int32

//export wasmos_sys_wasm_event_loop_remove_hangup_hook
func wasmEventLoopRemoveHangupHook(*EventLoop, *HangupHook)

//export wasmos_sys_wasm_event_loop_add_park_hook
func wasmEventLoopAddParkHook(*EventLoop, *ParkHook) int32

//export wasmos_sys_wasm_event_loop_remove_park_hook
func wasmEventLoopRemoveParkHook(*EventLoop, *ParkHook)

//export wasmos_sys_wasm_ipc_future_init
func wasmIPCFutureInit(*IPCFuture, IPCReplyStatus, unsafe.Pointer)

//export wasmos_sys_wasm_ipc_future_send
func wasmIPCFutureSend(*EventLoop, *IPCFuture, int32, int32, int32, int32, int32, int32, int32, *int32) *Future

//export wasmos_sys_wasm_ipc_future_cancel
func wasmIPCFutureCancel(*IPCFuture, int32)

//export wasmos_sys_wasm_ipc_future_reply
func wasmIPCFutureReply(*IPCFuture) *IPCFutureReply

//export wasmos_sys_wasm_fs_request_init
func wasmFSRequestInit(*FSRequest)

//export wasmos_sys_wasm_fs_request_send
func wasmFSRequestSend(*EventLoop, *FSRequest, int32, uint32, *byte, uint32, *byte, uint32) *Future

//export wasmos_sys_wasm_fs_request_reply
func wasmFSRequestReply(*FSRequest) *IPCFutureReply

//export wasmos_sys_wasm_fs_request_result
func wasmFSRequestResult(*FSRequest, *IPCFutureReply) int32

//export wasmos_sys_wasm_fs_request_cancel
func wasmFSRequestCancel(*FSRequest)

//export wasmos_sys_wasm_fs_open_async
func wasmFSOpenAsync(*EventLoop, *FSRequest, int32, *byte, int32) *Future

//export wasmos_sys_wasm_fs_read_async
func wasmFSReadAsync(*EventLoop, *FSRequest, int32, int32, *byte, int32) *Future

//export wasmos_sys_wasm_fs_write_async
func wasmFSWriteAsync(*EventLoop, *FSRequest, int32, int32, *byte, int32) *Future

//export wasmos_sys_wasm_fs_close_async
func wasmFSCloseAsync(*EventLoop, *FSRequest, int32, int32) *Future

//export wasmos_sys_wasm_fs_unlink_async
func wasmFSUnlinkAsync(*EventLoop, *FSRequest, int32, *byte) *Future

//export wasmos_sys_wasm_fs_stat_async
func wasmFSStatAsync(*EventLoop, *FSRequest, int32, *byte, int32) *Future

//export wasmos_go_coroutine_start
func wasmGoCoroutineStart(*Runtime, *Coroutine, uint32) *Future

//export wasmos_go_future_then
func wasmGoFutureThen(*Runtime, *Future, *Continuation, uint32) *Future

//export wasmos_go_future_then_flat
func wasmGoFutureThenFlat(*Runtime, *Future, *Continuation, *Continuation, uint32) *Future

//export wasmos_go_async_app_run
func wasmGoAsyncAppRun() int32

//export wasmos_sys_wasm_async_event_loop
func wasmAsyncAppEventLoop() *EventLoop

//export wasmos_sys_wasm_async_reply_endpoint
func wasmAsyncAppReplyEndpoint() int32

//export wasmos_sys_wasm_async_runtime
func wasmAsyncAppRuntime() *Runtime

// Init zeroes the runtime. Any coroutine still queued on it is forgotten, so
// only init a runtime that is not being driven.
func (r *Runtime) Init() {
	wasmRuntimeInit(r)
}

// Run resumes ready coroutines and dispatches settled continuations until both
// queues are empty, returning the number of coroutine resumptions, or -1 when
// called re-entrantly from inside a task or continuation. Coroutines parked on
// futures nothing settles are left parked.
func (r *Runtime) Run() int32 {
	return wasmCoroutineRun(r)
}

// RunBudget is Run with at most budget coroutine resumptions; queued
// continuations are still drained to exhaustion afterwards, and a budget of 0
// dispatches continuations only.
func (r *Runtime) RunBudget(budget uintptr) int32 {
	return wasmCoroutineRunBudget(r, budget)
}

// Start schedules a C task function on runtime and returns its completion
// future, or nil when the arguments are unusable or the coroutine is neither new
// nor dead. resume is a wasm table address; a Go task uses StartTask instead.
// user is borrowed and must outlive the task.
func (c *Coroutine) Start(runtime *Runtime, resume Callback, user unsafe.Pointer) *Future {
	if runtime == nil || resume == 0 {
		return nil
	}
	return wasmAsyncStart(runtime, c, resume, user)
}

// StartTask uses the C trampoline and the exported Go dispatcher below. taskID
// is caller-assigned, so multiple Go coroutines can be active concurrently.
//
// The dispatcher is not part of this file: the application must itself export
// wasmos_go_coroutine_resume(taskID uint32, out *uintptr) int32 and route taskID
// to its own task registry. It returns the completion future, or nil for a nil
// runtime or a zero taskID.
func (c *Coroutine) StartTask(runtime *Runtime, taskID uint32) *Future {
	if runtime == nil || taskID == 0 {
		return nil
	}
	return wasmGoCoroutineStart(runtime, c, taskID)
}

// RunAsyncApp enters the C-owned application wrapper.  start is called once
// from its root coroutine; it returns the terminal future for the app chain.
//
// It blocks until that future settles: the wrapper alternates one coroutine step
// with one event-loop poll, parking on its reply endpoint whenever the root task
// waits, so it never spins. The return is the chain's resolved value truncated
// to int32, or the status a rejected chain failed with, or the runtime's packed
// code for a reply endpoint or root coroutine that could not be created; -1 for
// a nil start, a start that returns nil, and a second concurrent call (the wrapper
// state is package-level and is never cleared, so RunAsyncApp succeeds once per
// process).
func RunAsyncApp(start func() *Future) int32 {
	// TODO(#577): this -1, and the resume's for a nil chain or an await that
	// fails, become the app's exit status; they want a packed code (as in the
	// C runtime, WASMOS_ERR_DRIVER_EVENT_LOOP).
	if start == nil || goAsyncAppStart != nil {
		return -1
	}
	goAsyncAppStart, goAsyncAppCompletion, goAsyncAppStarted = start, nil, false
	return wasmGoAsyncAppRun()
}

// AsyncAppLoop returns the event loop the wrapper owns, or nil outside a live
// RunAsyncApp.
func AsyncAppLoop() *EventLoop {
	return wasmAsyncAppEventLoop()
}

// AsyncAppReplyEndpoint returns the private endpoint the wrapper created for
// replies, or -1 outside a live RunAsyncApp.
func AsyncAppReplyEndpoint() int32 {
	return wasmAsyncAppReplyEndpoint()
}

// AsyncAppRuntime returns the coroutine runtime the wrapper owns, or nil outside
// a live RunAsyncApp.
func AsyncAppRuntime() *Runtime {
	return wasmAsyncAppRuntime()
}

// wasmosGoAsyncAppResume is the root task the C wrapper resumes. It calls the
// RunAsyncApp start function once, then awaits the chain's terminal future,
// yielding while it is pending. Not called by application code.
//
//go:export wasmos_go_async_app_resume
func wasmosGoAsyncAppResume(out *uintptr) int32 {
	if !goAsyncAppStarted {
		goAsyncAppStarted, goAsyncAppCompletion = true, goAsyncAppStart()
	}
	if goAsyncAppCompletion == nil {
		return -1
	}
	value, status := goAsyncAppCompletion.Await()
	if status == AwaitPending {
		return TaskYielded
	}
	*out = value
	return status
}

// Join awaits this coroutine's completion from inside another task and returns
// (result, status): status 0 means the coroutine finished and result is its
// value, AwaitPending means the caller was parked and must return TaskYielded,
// and a negative status is the coroutine's failure. Not a blocking join --
// called outside a running coroutine it returns -1.
func (c *Coroutine) Join() (int32, int32) {
	var result int32
	status := wasmCoroutineJoin(c, &result)
	return result, status
}

// Init resets the future to pending and makes p the only handle that can settle
// it. Any coroutine still parked on the previous incarnation is dropped and
// never woken. Nil arguments are ignored.
func (f *Future) Init(p *Promise) {
	if f != nil && p != nil {
		wasmFutureInit(f, p)
	}
}

// Poll returns settled=false while the result is pending. A settled status of
// zero is success; a negative status is failure.
// It neither parks nor consumes the result: a settled future keeps answering.
func (f *Future) Poll() (value uintptr, status int32, settled bool) {
	settled = wasmFuturePoll(f, &status, &value)
	return
}

// Await returns zero or a negative failure status when settled, or AwaitPending
// after registering the currently running stackless coroutine as a waiter.
//
// On AwaitPending the task MUST return TaskYielded straight away without using
// the value: it is resumed from the top when the future settles, so its own
// state machine has to re-enter at the same point. A -1 without parking is the
// runtime refusing the await -- no coroutine is running, or the future belongs
// to another runtime.
func (f *Future) Await() (value uintptr, status int32) {
	status = wasmFutureAwait(f, &value)
	return
}

// Then registers C callbacks (wasm table addresses) on this future and returns
// the child future that settles with their result, or nil for nil arguments.
// The callbacks never run inline: they are queued on the runtime -- at once if
// the future has already settled -- and dispatched from Run/RunBudget. A Go
// callback goes through ThenGo instead.
func (f *Future) Then(runtime *Runtime, continuation *Continuation, success Callback, failure Callback, user unsafe.Pointer) *Future {
	if runtime == nil || continuation == nil {
		return nil
	}
	return wasmFutureThen(runtime, f, continuation, success, failure, user)
}

// ThenGo dispatches Go callbacks through the stable C trampoline.  Callbacks
// run from the runtime queue after settlement; no application polling or task
// suspension is exposed.  The returned future carries the callback result.
//
// Exactly one of success/failure runs, chosen by how the source settled, and it
// runs at most once; the registration slot is released as soon as it fires.
// Returns nil for nil arguments, for two nil callbacks, or when all 32 callback
// slots are in use. continuation must stay live until the callback has run:
// TinyGo keeps a local whose address only reaches C on the stack, so a
// continuation for a future that settles after the registering function
// returns belongs in package state or in a record Go code keeps.
func (f *Future) ThenGo(runtime *Runtime, continuation *Continuation, success FutureSuccess, failure FutureError) *Future {
	if f == nil || runtime == nil || continuation == nil || (success == nil && failure == nil) {
		return nil
	}
	for i := 0; i < goFutureCallbackMax; i++ {
		if goFutureSuccess[i] == nil && goFutureError[i] == nil && goFutureChain[i] == nil {
			goFutureSuccess[i], goFutureError[i] = success, failure
			return wasmGoFutureThen(runtime, f, continuation, uint32(i+1))
		}
	}
	return nil
}

// ThenFlatGo is ThenGo for a chaining callback: next returns the future whose
// eventual result the returned child future adopts, using adopt as the storage
// for that second registration. A rejected source skips next and forwards the
// status. Both continuation records must stay live until the chain settles;
// returns nil for nil arguments or an exhausted callback table.
func (f *Future) ThenFlatGo(runtime *Runtime, continuation, adopt *Continuation, next FutureChain) *Future {
	if f == nil || runtime == nil || continuation == nil || adopt == nil || next == nil {
		return nil
	}
	for i := 0; i < goFutureCallbackMax; i++ {
		if goFutureSuccess[i] == nil && goFutureError[i] == nil && goFutureChain[i] == nil {
			goFutureChain[i] = next
			return wasmGoFutureThenFlat(runtime, f, continuation, adopt, uint32(i+1))
		}
	}
	return nil
}

// releaseGoCallback frees a registration once its callback has run, so the
// fixed goFutureCallbackMax table cannot fill up permanently and start refusing
// every further ThenGo/ThenFlatGo in a long-running service.
//
// The C runtime dispatches a continuation at most once -- continuation_dispatch
// clears active and future before invoking -- so the slot is dead as soon as any
// of the three entry points below fires. Both the plain and the flat variant are
// covered: wasmos_go_future_then_flat passes ONE id as both the chain and the
// error callback, so a rejected flat chain releases through the error path.
func releaseGoCallback(callbackID uint32) {
	if callbackID == 0 || callbackID > goFutureCallbackMax {
		return
	}
	i := callbackID - 1
	goFutureSuccess[i] = nil
	goFutureError[i] = nil
	goFutureChain[i] = nil
}

// wasmosGoFutureChain is the C trampoline's entry point for a registered
// FutureChain; it returns the next future's address, or 0 when the id is stale.
// Not called by application code.
//
//go:export wasmos_go_future_chain
func wasmosGoFutureChain(callbackID uint32, value uintptr) uintptr {
	if callbackID == 0 || callbackID > goFutureCallbackMax || goFutureChain[callbackID-1] == nil {
		return 0
	}
	next := goFutureChain[callbackID-1](value)
	releaseGoCallback(callbackID)
	return uintptr(unsafe.Pointer(next))
}

// wasmosGoFutureSuccess is the C trampoline's entry point for a registered
// FutureSuccess; a stale id returns -1, rejecting the child. Not called by
// application code.
//
//go:export wasmos_go_future_success
func wasmosGoFutureSuccess(callbackID uint32, value uintptr, out *uintptr) int32 {
	// TODO(#664): the stale-id -1 below, and the -1 a nil Map/Then result
	// rejects a chain with, reach the awaiting code as a status that names no
	// refusal; they want a packed code.
	if callbackID == 0 || callbackID > goFutureCallbackMax || goFutureSuccess[callbackID-1] == nil {
		return -1
	}
	value, status := goFutureSuccess[callbackID-1](value)
	releaseGoCallback(callbackID)
	*out = value
	return status
}

// wasmosGoFutureError is the C trampoline's entry point for a registered
// FutureError, and also the error path of a flat chain, where it passes the
// status through. Not called by application code.
//
//go:export wasmos_go_future_error
func wasmosGoFutureError(callbackID uint32, status int32, out *uintptr) int32 {
	if callbackID == 0 || callbackID > goFutureCallbackMax {
		return status
	}
	if goFutureError[callbackID-1] == nil {
		// A flat chain that rejected: the id is registered as a chain callback
		// only, and its error path is this pass-through. Still release it.
		releaseGoCallback(callbackID)
		return status
	}
	value, nextStatus := goFutureError[callbackID-1](status)
	releaseGoCallback(callbackID)
	*out = value
	return nextStatus
}

// Resolve settles the bound future as ready with value, waking every parked
// waiter and queueing every registered continuation. It returns false when there
// is no bound future or it has already settled.
func (p *Promise) Resolve(value uintptr) bool {
	return p != nil && wasmPromiseResolve(p, value)
}

// Reject settles the bound future as failed with status, which must be negative:
// a zero or positive status is refused and returns false, as does an
// already-settled future.
func (p *Promise) Reject(status int32) bool {
	return p != nil && status < 0 && wasmPromiseReject(p, status)
}

// Init binds the loop to receiverEndpoint and seeds its request ids at
// requestIDBase, clearing both tables. It also creates a select set over the
// endpoint so Poll can park; without one, Poll degrades to a non-blocking drain.
// Bases must not collide between loops in one process, since the request id is
// what routes a reply to its intent.
func (loop *EventLoop) Init(receiverEndpoint, requestIDBase int32) {
	if loop != nil {
		wasmEventLoopInit(loop, receiverEndpoint, requestIDBase)
	}
}

// Poll dispatches up to budget messages (0 means 1) and returns how many were
// handled. A message carrying an in-flight request id from the endpoint that
// request went to resolves that intent, otherwise a type handler runs,
// otherwise the default handler; anything unclaimed is dropped. With nothing
// queued the first iteration parks on the select set instead of spinning. A
// nil loop is WASMOS_ERR_LIBSYS_BAD_ARGS.
func (loop *EventLoop) Poll(budget int32) int32 {
	return wasmEventLoopPoll(loop, budget)
}

// Drain dispatches up to budget messages that are already queued (0 means 1)
// and returns how many were handled; it never parks. For a caller that owns its
// own outer wait and only needs this loop's queue handled after waking. A nil
// loop is WASMOS_ERR_LIBSYS_BAD_ARGS.
func (loop *EventLoop) Drain(budget int32) int32 {
	return wasmEventLoopDrain(loop, budget)
}

// AddEndpoint makes the loop take messages from endpoint as well: it joins the
// loop's select set, Poll parks until any of the loop's endpoints has a
// message, and a handler tells them apart by the message's destination. At
// most seven besides the receiver (a select set watches eight). Returns 0, or
// WASMOS_INVAL (a nil loop included), WASMOS_FULL, WASMOS_NOENT (no select
// set) or the select_add failure.
func (loop *EventLoop) AddEndpoint(endpoint int32) int32 {
	return wasmEventLoopAddEndpoint(loop, endpoint)
}

// AddDoorbell makes the loop take the doorbell endpoint, a notification
// endpoint this process owns: it joins the select set, and every Poll and Drain
// takes it and calls onRing (a wasm table address) with user when it was
// raised, whether or not a message was delivered too. At most two per loop.
// Returns 0, or WASMOS_INVAL (a nil loop included), WASMOS_FULL, WASMOS_NOENT
// (no select set) or the select_add failure.
func (loop *EventLoop) AddDoorbell(endpoint int32, onRing Callback, user unsafe.Pointer) int32 {
	return wasmEventLoopAddDoorbell(loop, endpoint, onRing, user)
}

// AddTimer arms timer to call onExpire (a wasm table address) with user once,
// deadlineMs milliseconds from now, re-arming it if armed. A park is bounded by
// the earliest timer, and a poll runs the expired ones before it dispatches.
// The timer must stay live until it expires or is cancelled. Returns 0, or
// WASMOS_ERR_LIBSYS_BAD_ARGS for a nil loop, timer or callback or a negative
// deadlineMs.
func (loop *EventLoop) AddTimer(timer *Timer, deadlineMs int32, onExpire Callback, user unsafe.Pointer) int32 {
	return wasmEventLoopAddTimer(loop, timer, deadlineMs, onExpire, user)
}

// CancelTimer unlinks timer if it is armed; otherwise it does nothing.
func (loop *EventLoop) CancelTimer(timer *Timer) {
	if loop != nil {
		wasmEventLoopCancelTimer(loop, timer)
	}
}

// Armed reports whether the timer is linked into a loop, waiting for its
// deadline (wasmos_sys_timer_t.armed, the third word).
func (timer *Timer) Armed() bool {
	return timer.storage[2] != 0
}

// Init sets the callback (a wasm table address, called with user and the
// hangup message) that the hook runs for every hangup once added
// (wasmos_sys_hangup_hook_t: next, on_hangup, user).
func (hook *HangupHook) Init(onHangup Callback, user unsafe.Pointer) {
	hook.storage[0] = 0
	hook.storage[1] = uint32(onHangup)
	hook.storage[2] = uint32(uintptr(user))
}

// AddHangupHook adds hook, which then runs for every hangup the loop delivers,
// after the intents are released and before the type or default handler, in
// the order hooks were added. Returns 0, or WASMOS_ERR_LIBSYS_BAD_ARGS for a
// nil loop or hook or a hook without a callback.
func (loop *EventLoop) AddHangupHook(hook *HangupHook) int32 {
	return wasmEventLoopAddHangupHook(loop, hook)
}

// RemoveHangupHook removes hook; a hook that was not added is left alone.
func (loop *EventLoop) RemoveHangupHook(hook *HangupHook) {
	if loop != nil {
		wasmEventLoopRemoveHangupHook(loop, hook)
	}
}

// Init sets the callback (a wasm table address, called with user) that the
// hook runs before every park once added, ahead of the park's bound, so a
// timer it arms bounds that park (wasmos_sys_park_hook_t: next, on_park,
// user). The callback may remove its own hook, never another.
func (hook *ParkHook) Init(onPark Callback, user unsafe.Pointer) {
	hook.storage[0] = 0
	hook.storage[1] = uint32(onPark)
	hook.storage[2] = uint32(uintptr(user))
}

// AddParkHook adds hook, which then runs immediately before every park of the
// loop. Returns 0, or WASMOS_ERR_LIBSYS_BAD_ARGS for a nil loop or hook or a
// hook without a callback.
func (loop *EventLoop) AddParkHook(hook *ParkHook) int32 {
	return wasmEventLoopAddParkHook(loop, hook)
}

// RemoveParkHook removes hook; a hook that was not added is left alone.
func (loop *EventLoop) RemoveParkHook(hook *ParkHook) {
	if loop != nil {
		wasmEventLoopRemoveParkHook(loop, hook)
	}
}

// Init connects this caller-owned operation to a reply-status callback. The
// callback is a wasm table address and returns zero to resolve or a negative
// status to reject.
//
// It also zeroes the record and re-arms its future, so the same IPCFuture can
// serve another round trip. A zero replyStatus accepts any reply.
func (op *IPCFuture) Init(replyStatus IPCReplyStatus, user unsafe.Pointer) {
	if op != nil {
		wasmIPCFutureInit(op, replyStatus, user)
	}
}

// Send sends the request through loop and returns the future that settles when
// the reply is dispatched, plus the allocated request id.
//
// The future is nil when the record is already in flight or was not re-armed. A
// send that fails still returns the future, already rejected, so a caller that
// chained onto it observes the failure through the same path as a rejecting
// reply. The future resolves with the address of the stored reply.
func (op *IPCFuture) Send(loop *EventLoop, destination, source, msgType, arg0, arg1, arg2, arg3 int32) (*Future, int32) {
	if op == nil || loop == nil {
		return nil, 0
	}
	var requestID int32
	return wasmIPCFutureSend(loop, op, destination, source, msgType, arg0, arg1, arg2, arg3, &requestID), requestID
}

// Cancel stops tracking an in-flight request and rejects its future with status
// (a non-negative status becomes WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS). Only
// local tracking stops: a late reply from the peer is then dispatched as an
// ordinary message.
func (op *IPCFuture) Cancel(status int32) {
	if op != nil {
		wasmIPCFutureCancel(op, status)
	}
}

// Reply returns the stored reply record. It is meaningful only after the future
// settles -- it starts zeroed -- and is overwritten by the next Send.
func (op *IPCFuture) Reply() *IPCFutureReply {
	if op == nil {
		return nil
	}
	return wasmIPCFutureReply(op)
}

// Init resets the request to idle; the senders below re-run it themselves.
func (request *FSRequest) Init() {
	if request != nil {
		wasmFSRequestInit(request)
	}
}

// Send sends one request of opcode with payload (its request record, doc 33
// "Request payloads"; copied before the call returns) to fs-manager at
// fsEndpoint on loop's fs channel; the result, at most len(dst) bytes, lands in
// dst, which stays live until the future settles. The future is nil when the
// record is still in flight. payload and dst must be backed by array storage
// (see WriteAsync).
func (request *FSRequest) Send(loop *EventLoop, fsEndpoint int32, opcode uint32, payload []byte, dst []byte) *Future {
	if request == nil || loop == nil {
		return nil
	}
	var p, d *byte
	if len(payload) > 0 {
		p = &payload[0]
	}
	if len(dst) > 0 {
		d = &dst[0]
	}
	return wasmFSRequestSend(loop, request, fsEndpoint, opcode, p, uint32(len(payload)), d, uint32(len(dst)))
}

// Reply returns the reply words once the future resolved; zeroed before.
func (request *FSRequest) Reply() *IPCFutureReply {
	if request == nil {
		return nil
	}
	return wasmFSRequestReply(request)
}

// Open submits an open of the NUL-terminated path; path must include its
// terminator and is copied during this call. A nil future means the request
// could not be started (record in flight, path refused).
func (request *FSRequest) Open(loop *EventLoop, endpoint int32, path []byte, flags int32) *Future {
	if request == nil || len(path) == 0 {
		return nil
	}
	return wasmFSOpenAsync(loop, request, endpoint, &path[0], flags)
}

// Read submits a read of up to len(dst) bytes for fd into dst, which must stay
// live until the future settles. One request, so the byte count may be short.
func (request *FSRequest) Read(loop *EventLoop, endpoint, fd int32, dst []byte) *Future {
	if request == nil || len(dst) == 0 {
		return nil
	}
	return wasmFSReadAsync(loop, request, endpoint, fd, &dst[0], int32(len(dst)))
}

// Write submits a write of src to fd; src must stay live until the future
// settles and be backed by array storage rather than a heap slice (see
// WriteAsync). One request, so the byte count may be short.
func (request *FSRequest) Write(loop *EventLoop, endpoint, fd int32, src []byte) *Future {
	if request == nil || len(src) == 0 {
		return nil
	}
	return wasmFSWriteAsync(loop, request, endpoint, fd, &src[0], int32(len(src)))
}

// Close submits a close of fd; the reply's status comes back through Result.
func (request *FSRequest) Close(loop *EventLoop, endpoint, fd int32) *Future {
	if request == nil {
		return nil
	}
	return wasmFSCloseAsync(loop, request, endpoint, fd)
}

// Unlink submits a remove of the NUL-terminated path; see Open for the path
// contract. A refusal by the backend rejects the future.
func (request *FSRequest) Unlink(loop *EventLoop, endpoint int32, path []byte) *Future {
	if request == nil || len(path) == 0 {
		return nil
	}
	return wasmFSUnlinkAsync(loop, request, endpoint, &path[0])
}

// Stat submits a stat of the NUL-terminated path, following a final symlink;
// see Open for the path contract. On success Result returns the file size and
// the reply's Arg1 carries the mode bits.
func (request *FSRequest) Stat(loop *EventLoop, endpoint int32, path []byte) *Future {
	if request == nil || len(path) == 0 {
		return nil
	}
	return wasmFSStatAsync(loop, request, endpoint, &path[0], 0)
}

// Result returns the settled request's result -- the reply's Arg0 (an fd for
// open, a byte count for read/write, a size for stat) when it resolved, the
// negative packed code it rejected with otherwise; WASMOS_AGAIN before it
// settles -- and copies the reply into reply when non-nil. A nil request is
// WASMOS_ERR_FS_BAD_ARGS, as wasmos_sys_wasm_fs_request_result answers a NULL
// one.
func (request *FSRequest) Result(reply *IPCFutureReply) int32 {
	if request == nil {
		return WASMOS_ERR_FS_BAD_ARGS
	}
	return wasmFSRequestResult(request, reply)
}

// Cancel ends the request early with WASMOS_ERR_CHAN_CANCELLED: its future
// rejects before the call returns, and the record, its dst and its source are
// the caller's again. An ended or idle record, and a nil one, are left as they
// are.
func (request *FSRequest) Cancel() {
	if request != nil {
		wasmFSRequestCancel(request)
	}
}

// Result returns the operation's status or byte count; see FSRequest.Result.
// A read's bytes are already in its dst. The reply stays available through
// the operation's own record. A nil operation is WASMOS_ERR_FS_BAD_ARGS.
func (op *AsyncFSOperation) Result() int32 {
	if op == nil {
		return WASMOS_ERR_FS_BAD_ARGS
	}
	return op.operation.Result(&op.reply)
}

// Map chains a step that starts another operation: next receives this settled
// operation and returns the next one, whose future the returned future adopts.
// A nil next result rejects the chain with -1. The callback runs from the
// runtime's continuation queue, never inline, and only when this operation
// resolved -- a rejection forwards the status instead.
func (op *AsyncFSOperation) Map(next func(*AsyncFSOperation) *AsyncFSOperation) *Future {
	if op == nil || op.future == nil || next == nil {
		return nil
	}
	return op.future.ThenFlatGo(AsyncAppRuntime(), &op.continuation, &op.adopt, func(_ uintptr) *Future {
		nextOp := next(op)
		if nextOp == nil {
			return nil
		}
		return nextOp.future
	})
}

// Then follows JavaScript Promise semantics: the callback returns the next
// future and this returned future adopts its eventual result.
//
// The callback runs from the runtime's continuation queue after this operation
// resolves, never inline, and is skipped on rejection. Returns nil for a nil
// receiver, an operation that never started, or a nil callback. The operation
// holds one continuation pair, so only one Then or Map registration can be live
// on it at a time.
func (op *AsyncFSOperation) Then(next func(*AsyncFSOperation) *Future) *Future {
	if op == nil || op.future == nil || next == nil {
		return nil
	}
	return op.future.ThenFlatGo(AsyncAppRuntime(), &op.continuation, &op.adopt, func(_ uintptr) *Future { return next(op) })
}

// CatchGo registers only an error callback: a resolved source passes its value
// through to the child untouched, and a rejected one reaches failure, which may
// return 0 to convert the rejection into a resolved child. Shorthand for ThenGo
// with a nil success callback.
func (f *Future) CatchGo(runtime *Runtime, continuation *Continuation, failure FutureError) *Future {
	return f.ThenGo(runtime, continuation, nil, failure)
}

func asyncFSOperation() *AsyncFSOperation {
	return &AsyncFSOperation{}
}

// OpenAsync submits an open of path with flags on the RunAsyncApp wrapper's
// event loop, returning a chainable operation or nil.
//
// The six *Async starters below allocate a fresh AsyncFSOperation per call and
// are only usable inside a live RunAsyncApp: outside it the wrapper has no loop
// and the request cannot be sent. None of them blocks; the outcome is taken
// with Result once the operation settles, and a backend refusal rejects the
// future with the packed code its completion carries. path is
// copied into the operation and must be
// non-empty and under 256 bytes.
func (fsAPI) OpenAsync(path string, flags int32) *AsyncFSOperation {
	op := asyncFSOperation()
	if len(path) == 0 || len(path) >= len(op.path) {
		return nil
	}
	copy(op.path[:], path)
	op.path[len(path)] = 0
	op.future = op.operation.Open(AsyncAppLoop(), fsEndpoint(), op.path[:len(path)+1], flags)
	if op.future == nil {
		return nil
	}
	return op
}

// ReadAsync submits a read of up to len(dst) bytes for fd into dst, which must
// stay live until the operation settles; nil for an empty dst. One request, so
// the count may be short of len(dst).
func (fsAPI) ReadAsync(fd int32, dst []byte) *AsyncFSOperation {
	if len(dst) == 0 {
		return nil
	}
	op := asyncFSOperation()
	op.future = op.operation.Read(AsyncAppLoop(), fsEndpoint(), fd, dst)
	if op.future == nil {
		return nil
	}
	return op
}

// WriteAsync submits a write of src to fd, copying it into the operation's own
// staging array first, which the operation keeps until it settles. src need
// only be live for this call; nil when it is empty or longer than the 256-byte
// staging array.
func (fsAPI) WriteAsync(fd int32, src []byte) *AsyncFSOperation {
	op := asyncFSOperation()
	// Stage the payload into the operation's own array storage before crossing
	// into C.  TinyGo delivers a null pointer for the address of a heap-slice
	// element (&src[0]) passed to a C function of the runtime; the address of
	// an element in a fixed array field marshals correctly, so the caller's bytes
	// are copied into op.staging first.
	// TODO: chunk writes larger than the staging array like the synchronous File.Write.
	if len(src) == 0 || len(src) > len(op.staging) {
		return nil
	}
	copy(op.staging[:], src)
	op.future = op.operation.Write(AsyncAppLoop(), fsEndpoint(), fd, op.staging[:len(src)])
	if op.future == nil {
		return nil
	}
	return op
}

// CloseAsync submits a close of fd; Result returns the reply's status.
func (fsAPI) CloseAsync(fd int32) *AsyncFSOperation {
	op := asyncFSOperation()
	op.future = op.operation.Close(AsyncAppLoop(), fsEndpoint(), fd)
	if op.future == nil {
		return nil
	}
	return op
}

// UnlinkAsync submits a remove of path; a refusal by the backend rejects the
// operation's future.
func (fsAPI) UnlinkAsync(path string) *AsyncFSOperation {
	op := asyncFSOperation()
	if len(path) == 0 || len(path) >= len(op.path) {
		return nil
	}
	copy(op.path[:], path)
	op.path[len(path)] = 0
	op.future = op.operation.Unlink(AsyncAppLoop(), fsEndpoint(), op.path[:len(path)+1])
	if op.future == nil {
		return nil
	}
	return op
}

// StatAsync submits a stat of path; the operation rejects when the path does not
// exist, and on success Result returns the file size.
func (fsAPI) StatAsync(path string) *AsyncFSOperation {
	op := asyncFSOperation()
	if len(path) == 0 || len(path) >= len(op.path) {
		return nil
	}
	copy(op.path[:], path)
	op.path[len(path)] = 0
	op.future = op.operation.Stat(AsyncAppLoop(), fsEndpoint(), op.path[:len(path)+1])
	if op.future == nil {
		return nil
	}
	return op
}

// Race settles with the first input result, success or failure. inputs and
// continuations must have identical non-zero lengths and g must not still be
// active from an earlier unsettled call; otherwise Race returns nil with no
// continuation registered. The group storage, including this slice pair, must
// stay live until the returned future settles, at which point the runtime
// releases the continuations still registered on the losing inputs (see
// wasmos_future_group in coroutine_wasm.h). Reuse g only after every consumer
// of its previous future has run: a new start resets that future, stranding a
// continuation still chained on it or handing it the new result (#989).
func (g *FutureGroup) Race(runtime *Runtime, inputs []*Future, continuations []Continuation) *Future {
	if runtime == nil || len(inputs) == 0 || len(inputs) != len(continuations) {
		return nil
	}
	return wasmFutureRace(runtime, g, unsafe.Pointer(&inputs[0]), uintptr(len(inputs)), &continuations[0])
}

// All settles successfully once every input succeeds, with values receiving each
// result in input order, or rejects on the first failure. All three slices must
// have identical non-zero lengths and stay live until the returned future
// settles; a rejection releases the continuations still registered on the
// inputs that had not settled yet.
func (g *FutureGroup) All(runtime *Runtime, inputs []*Future, values []uintptr, continuations []Continuation) *Future {
	if runtime == nil || len(inputs) == 0 || len(inputs) != len(values) || len(inputs) != len(continuations) {
		return nil
	}
	return wasmFutureAll(runtime, g, unsafe.Pointer(&inputs[0]), uintptr(len(inputs)), &values[0], &continuations[0])
}
