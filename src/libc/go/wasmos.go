package main

import "unsafe"

const (
	fsIPCOpenReq     int32 = 0x400
	fsIPCReadReq     int32 = 0x401
	fsIPCWriteReq    int32 = 0x406
	fsIPCCloseReq    int32 = 0x402
	fsIPCStatReq     int32 = 0x403
	fsIPCSeekReq     int32 = 0x405
	fsIPCUnlinkReq   int32 = 0x407
	fsIPCMkdirReq    int32 = 0x408
	fsIPCRmdirReq    int32 = 0x409
	fsIPCReaddirReq  int32 = 0x410
	fsIPCSymlinkReq  int32 = 0x416
	fsIPCReadlinkReq int32 = 0x417
	// fsPathNoFollow is FS_PATH_NOFOLLOW (abi/constants.yaml): STAT reports a
	// final link itself.
	fsPathNoFollow int32 = 0x20000
	fsIPCResp      int32 = 0x480
	fsIPCError     int32 = 0x4FF
)

// fsInflightRetryLimit is how many WASMOS_ERR_FS_CLIENT_INFLIGHT answers one FS
// request takes before it reports CLIENT_INFLIGHT, as the C binding does
// (WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT, src/libsys/wasm/include/wasmos/libsys.h).
const fsInflightRetryLimit = 256

const (
	// WASMOS_IPC_HANGUP (abi/opcodes.yaml) and WASMOS_NOENT (abi/errors.yaml).
	wasmosIPCHangup int32 = 0xFF03
	wasmosNoEnt     int32 = -4
)

// SeekSet, SeekCur and SeekEnd are the whence values for File.Seek: the new
// offset is measured from the start of the file, from the current offset, or
// from the file size. The FS backend refuses a resulting offset outside
// [0, size], so seeking past the end fails instead of extending the file.
//
// SIFMT masks the file-type bits of FileStat.Mode, POSIX-valued: SIFREG,
// SIFDIR, or SIFLNK, which only Lstat reports; Stat follows a link to what it
// names. Everything else is masked off.
//
// O_RDONLY..O_NOFOLLOW are POSIX-valued open flags. Bit 0 is the access mode
// (O_RDONLY or O_WRONLY); O_APPEND, O_CREAT and O_TRUNC are modifiers the FS
// backend accepts only alongside O_WRONLY. O_NOFOLLOW, valid with either,
// refuses a symbolic link named by the last component (FS_PATH_NOFOLLOW). There
// is no read/write mode: any other bit is rejected.
const (
	SeekSet     int32 = 0
	SeekCur     int32 = 1
	SeekEnd     int32 = 2
	SIFMT       int32 = 0xF000
	SIFREG      int32 = 0x8000
	SIFDIR      int32 = 0x4000
	SIFLNK      int32 = 0xA000
	SIFCHR      int32 = 0x2000 // a character device: a sysfs stream such as /dev/null
	O_RDONLY    int32 = 0
	O_WRONLY    int32 = 1
	O_APPEND    int32 = 0x0008
	O_CREAT     int32 = 0x0040
	O_TRUNC     int32 = 0x0200
	O_NOFOLLOW  int32 = 0x20000
	xferGrantRW int32 = 0x3
)

// Error is a call's outcome. ErrOK and the positive values below are this
// port's own; a NEGATIVE value is a packed abi/errors.yaml code passed through
// unchanged -- a request the filesystem refuses fails with the code its error
// reply carries, a WASMOS_ERR_FS_* code or a backend's own that fs-manager
// relays, so int32(err) == WASMOS_ERR_FS_NOT_FOUND tests for a missing path. The
// constants are generated beside this file (wasmos_status.go).
type Error int32

// Error values. ErrOK is success and is what a call returns when it worked; the
// rest are the port's own failure modes:
//
//	ErrBadResponse     a reply arrived but did not match the request: an
//	                   unexpected message type, an error reply carrying no
//	                   code, or a field out of the range the protocol allows
//	ErrBufferTooSmall  the path plus its NUL does not fit the transfer buffer
//	ErrHostCallFailed  a host call refused the operation
//	ErrInvalidArgument an empty path, or a ReadLine buffer under two bytes
//	ErrNameTooLong     the path plus its NUL exceeds the 256-byte staging buffer
//	ErrNotAvailable    no FS service, no endpoint, or no transfer buffer
//	ErrPeerGone        the server of an IPC call has no owner, or its owner
//	                   ended before answering
const (
	ErrOK Error = iota
	ErrBadResponse
	ErrBufferTooSmall
	ErrHostCallFailed
	ErrInvalidArgument
	ErrNameTooLong
	ErrNotAvailable
	ErrPeerGone
)

//go:wasmimport wasmos console_write
func consoleWrite(ptr uint32, len uint32) int32

//go:wasmimport wasmos console_read
func consoleRead(ptr uint32, len uint32) int32

//go:wasmimport wasmos proc_exit
func procExit(status int32) int32

//go:wasmimport wasmos ipc_create_endpoint
func ipcCreateEndpoint() int32

//go:wasmimport wasmos ipc_send
func ipcSend(destinationEndpoint int32, sourceEndpoint int32, msgType int32, requestID int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) int32

// The host writes the messages and keeps no reference to out, so it does not
// escape: a caller's receive buffer stays on its stack, off a heap that never
// frees (heap.go). TinyGo refuses a struct pointer in a wasmimport signature;
// unsafe.Pointer is the linear-memory offset.
//
//go:wasmimport wasmos ipc_recv_messages
//go:noescape
func ipcRecvMessages(endpoint int32, out unsafe.Pointer, len int32) int32

//go:wasmimport wasmos ipc_try_recv_messages
//go:noescape
func ipcTryRecvMessages(endpoint int32, out unsafe.Pointer, len int32) int32

//go:wasmimport wasmos ipc_peer_await
func ipcPeerAwait(waiter int32, awaited int32) int32

//go:wasmimport wasmos fs_endpoint
func fsEndpoint() int32

//go:wasmimport wasmos xfer_buffer_size
func fsBufferSize() int32

//go:wasmimport wasmos xfer_buffer_acquire
func xferBufferAcquire(minimumSize int32) int32

//go:wasmimport wasmos xfer_buffer_borrow
func xferBufferBorrow(granteeEndpoint int32, bufferID int32, flags int32) int32

//go:wasmimport wasmos xfer_buffer_release
func xferBufferRelease(bufferID int32) int32

//go:wasmimport wasmos xfer_buffer_write
func fsBufferWrite(bufferID int32, ptr uint32, len uint32, offset uint32) int32

//go:wasmimport wasmos xfer_buffer_read
func fsBufferCopy(bufferID int32, ptr uint32, len uint32, offset uint32) int32

//go:wasmimport wasmos thread_gettid
func threadGetTid() int32

//go:wasmimport wasmos thread_yield
func threadYield() int32

//go:wasmimport wasmos mutex_try_lock
func mutexTryLock(ptr uint32) int32

//go:wasmimport wasmos mutex_unlock
func mutexUnlock(ptr uint32) int32

//go:wasmimport wasmos spawn_info_buffer
func spawnInfoBuffer() int32

var fsReplyEndpoint int32 = -1
var fsRequestID int32 = 1
var ipcReplyEndpoint int32 = -1
var ipcRequestID int32 = 1
var startup = startupAPI{}

// spawnInfo is the process-startup contract, mirroring wasmos_spawn_info_t in
// wasmos_spawn_info.h. Field order and widths are the wire layout: the header is
// read straight out of the spawn-info transfer buffer.
type spawnInfo struct {
	magic        uint32
	version      uint32
	headerSize   uint32
	procEndpoint uint32
	tty          uint32
	moduleCount  uint32
	moduleIndex  uint32
	argsOff      uint32
	argsLen      uint32
}

// spawnInfoMagic is 'W','S','P','I' packed high byte first
// (WASMOS_SPAWN_INFO_MAGIC).
const spawnInfoMagic uint32 = 0x57535049

const (
	cliArgsBufLen = 256
	cliArgsMax    = 16
)

var gSpawnInfo spawnInfo
var gCLIArgsRaw [cliArgsBufLen]byte
var gCLIArgs [cliArgsMax]string
var gCLIArgc int

// loadSpawnInfo reads this process's spawn-info header into gSpawnInfo.
//
// The whole record is zeroed unless the read succeeds AND the magic matches, so
// a buffer that is absent, short, or not a spawn-info record leaves every
// accessor reporting 0 rather than whatever bytes were there.
func loadSpawnInfo() {
	gSpawnInfo = spawnInfo{}
	bid := spawnInfoBuffer()
	if bid <= 0 {
		return
	}
	ptr := uint32(uintptr(unsafe.Pointer(&gSpawnInfo)))
	if fsBufferCopy(bid, ptr, uint32(unsafe.Sizeof(gSpawnInfo)), 0) != 0 ||
		gSpawnInfo.magic != spawnInfoMagic {
		gSpawnInfo = spawnInfo{}
	}
}

// parseCLIArgs reads the argument list that follows the header and splits it.
//
// The list holds each argument followed by a NUL, so an argument is every
// byte up to its NUL, spaces included (matching the C, Zig and Rust ports). At
// most cliArgsMax arguments and cliArgsBufLen bytes survive; an argument cut
// by that bound (no NUL in what was read) is dropped whole.
func parseCLIArgs() {
	gCLIArgc = 0
	if gSpawnInfo.magic != spawnInfoMagic || gSpawnInfo.argsLen == 0 {
		return
	}
	bid := spawnInfoBuffer()
	if bid <= 0 {
		return
	}
	n := int(gSpawnInfo.argsLen)
	if n > cliArgsBufLen {
		n = cliArgsBufLen
	}
	ptr := uint32(uintptr(unsafe.Pointer(&gCLIArgsRaw[0])))
	if fsBufferCopy(bid, ptr, uint32(n), gSpawnInfo.argsOff) != 0 {
		return
	}

	start := 0
	for pos := 0; pos < n && gCLIArgc < cliArgsMax; pos++ {
		if gCLIArgsRaw[pos] == 0 {
			gCLIArgs[gCLIArgc] = string(gCLIArgsRaw[start:pos])
			gCLIArgc++
			start = pos + 1
		}
	}
}

type stdAPI struct{}

var std = stdAPI{}

// IPCReply is one received message, laid out as wasmos_ipc_message_t (32
// bytes, abi/hostcalls.yaml ipc_recv_messages) so the receive host calls write
// it in place. The four argument words are protocol-defined; Source is the
// endpoint to address a reply to, Destination the endpoint it arrived on.
type IPCReply struct {
	Type        int32
	RequestID   int32
	Arg0        int32
	Arg1        int32
	Arg2        int32
	Arg3        int32
	Source      int32
	Destination int32
}

// ipcReplySize is sizeof(wasmos_ipc_message_t); the two array types fail to
// compile if IPCReply is any other size.
const ipcReplySize = 32

var _ [ipcReplySize - unsafe.Sizeof(IPCReply{})]byte
var _ [unsafe.Sizeof(IPCReply{}) - ipcReplySize]byte

type ipcAPI struct{}

var ipc = ipcAPI{}

// Mutex is a recursive mutex whose state lives in guest memory and whose
// arbitration is done by the kernel, layout-compatible with wasmos_mutex_t.
// OwnerTID is the thread id of the current owner (0 when unlocked) and
// RecursionDepth the number of unmatched acquisitions it holds; both are written
// by the kernel.
//
// The kernel link tables export no wasmos.mutex_try_lock or mutex_unlock
// (FIXME(user-mutex-import) in src/libc/include/wasmos/api.h), so a module that
// actually calls these fails to instantiate on an unresolved import.
type Mutex struct {
	OwnerTID       uint32
	RecursionDepth uint32
}

// Init resets the mutex to the unlocked state, and does nothing on a nil
// receiver. Zeroing a mutex another thread holds loses that ownership, so only
// init one nobody has locked.
func (m *Mutex) Init() {
	if m == nil {
		return
	}
	m.OwnerTID = 0
	m.RecursionDepth = 0
}

// CurrentTID returns the calling thread's id, as the kernel records it in
// Mutex.OwnerTID.
func CurrentTID() int32 {
	return threadGetTid()
}

// TryLock makes one acquisition attempt without blocking: 0 when the mutex is
// now held by this thread (raising RecursionDepth if it already was), 1 when
// another thread owns it, negative on error or a nil receiver.
func (m *Mutex) TryLock() int32 {
	if m == nil {
		return -1
	}
	return mutexTryLock(uint32(uintptr(unsafe.Pointer(m))))
}

// Lock acquires the mutex, yielding the thread between attempts while another
// owner holds it. It returns 0 once held, or the negative code that ended the
// retry loop. This is a yield-spin, not a sleep.
func (m *Mutex) Lock() int32 {
	if m == nil {
		return -1
	}
	for {
		rc := m.TryLock()
		if rc != 1 {
			return rc
		}
		threadYield()
	}
}

// Unlock drops one acquisition, releasing the mutex when RecursionDepth reaches
// zero. It returns 0 on success, negative when the caller is not the owner or
// the receiver is nil.
func (m *Mutex) Unlock() int32 {
	if m == nil {
		return -1
	}
	return mutexUnlock(uint32(uintptr(unsafe.Pointer(m))))
}

func ensureIPCReplyEndpoint() (int32, Error) {
	if ipcReplyEndpoint >= 0 {
		return ipcReplyEndpoint, ErrOK
	}
	ep := ipcCreateEndpoint()
	if ep < 0 {
		return -1, ErrNotAvailable
	}
	ipcReplyEndpoint = ep
	return ep, ErrOK
}

func nextIPCRequestID() int32 {
	id := ipcRequestID
	ipcRequestID++
	if ipcRequestID < 1 {
		ipcRequestID = 1
	}
	return id
}

// ipcBatchBytes is the byte length of out for a batch receive, or 0 when out
// is empty or too long for the int32 length the host call takes.
func ipcBatchBytes(out []IPCReply) int32 {
	if len(out) == 0 || len(out) > 0x7FFFFFFF/ipcReplySize {
		return 0
	}
	return int32(len(out) * ipcReplySize)
}

// Call sends a request to server and blocks until its reply arrives on the
// per-context managed reply endpoint: the first message carrying this call's
// request id AND sent from server, the rule wasmos_ipc_call applies. Every other
// message that lands there meanwhile is consumed and DISCARDED, so a component
// that must not lose those uses an EventLoop instead.
//
// Before sending, Call registers an await on server (ipc_peer_await), so the
// kernel reports server's end on the reply endpoint even if it never answered;
// that hangup, or a server with no owner to begin with, returns ErrPeerGone
// (docs/architecture/09-process-and-ipc.md, "Peer Hangup"). There is no
// timeout: a server that lives and never answers blocks the caller indefinitely.
func (ipcAPI) Call(server int32, msgType int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) (IPCReply, Error) {
	replyEp, err := ensureIPCReplyEndpoint()
	if err != ErrOK {
		return IPCReply{}, err
	}
	if ipcPeerAwait(replyEp, server) == wasmosNoEnt {
		return IPCReply{}, ErrPeerGone
	}
	requestID := nextIPCRequestID()
	if ipcSend(server, replyEp, msgType, requestID, arg0, arg1, arg2, arg3) != 0 {
		return IPCReply{}, ErrHostCallFailed
	}
	for {
		msg, err := ipc.Recv(replyEp)
		if err != ErrOK {
			return IPCReply{}, err
		}
		if msg.Type == wasmosIPCHangup && msg.Arg0 == server {
			return IPCReply{}, ErrPeerGone
		}
		if msg.RequestID == requestID && msg.Source == server {
			return msg, ErrOK
		}
	}
}

// Recv blocks until a message arrives on endpoint (for servers).
// It parks the process indefinitely: no timeout, no interruption. Every message
// queued on endpoint is returned, replies and requests alike, so a server that
// also issues requests must demultiplex on RequestID itself. The message
// arrives whole, in one host call; a refused receive returns the code
// ipc_recv_messages reports, as RecvBatch does.
func (ipcAPI) Recv(endpoint int32) (IPCReply, Error) {
	var msg [1]IPCReply
	if _, err := ipc.RecvBatch(endpoint, msg[:]); err != ErrOK {
		return IPCReply{}, err
	}
	return msg[0], ErrOK
}

// TryRecv takes the next message queued on endpoint without blocking. ok is
// false when the queue is empty; a refused receive returns its code, as
// TryRecvBatch does.
func (ipcAPI) TryRecv(endpoint int32) (msg IPCReply, ok bool, err Error) {
	var one [1]IPCReply
	n, err := ipc.TryRecvBatch(endpoint, one[:])
	if err != ErrOK || n == 0 {
		return IPCReply{}, false, err
	}
	return one[0], true, ErrOK
}

// RecvBatch blocks until a message is queued on endpoint, then takes up to
// len(out) queued messages into out in queue order, without waiting for more
// than the first, in one host call. It returns how many it wrote, at least 1.
// ErrInvalidArgument for an empty out, refused before the host call. A refused
// receive returns the packed code ipc_recv_messages reports, unchanged
// (abi/hostcalls.yaml): WASMOS_NOENT for an endpoint that does not exist,
// WASMOS_DENIED for one the caller does not own, and so on. ErrBadResponse if
// the host reports zero messages, which its contract rules out.
func (ipcAPI) RecvBatch(endpoint int32, out []IPCReply) (int, Error) {
	size := ipcBatchBytes(out)
	if size == 0 {
		return 0, ErrInvalidArgument
	}
	n := ipcRecvMessages(endpoint, unsafe.Pointer(&out[0]), size)
	if n < 0 {
		return 0, Error(n)
	}
	if n == 0 {
		return 0, ErrBadResponse
	}
	return int(n), ErrOK
}

// TryRecvBatch is RecvBatch without blocking: it returns 0 when nothing is
// queued on endpoint, and the same error codes otherwise.
func (ipcAPI) TryRecvBatch(endpoint int32, out []IPCReply) (int, Error) {
	size := ipcBatchBytes(out)
	if size == 0 {
		return 0, ErrInvalidArgument
	}
	n := ipcTryRecvMessages(endpoint, unsafe.Pointer(&out[0]), size)
	if n < 0 {
		return 0, Error(n)
	}
	return int(n), ErrOK
}

// Reply sends a reply from a server back to the caller's private reply endpoint.
// source should be the server's own service endpoint.
// destination should be req.Source from the incoming request.
// requestID must be echoed from the request or the caller cannot match the
// reply. It returns once the message is queued, not once the peer has read it;
// ErrHostCallFailed means the send itself was refused.
func (ipcAPI) Reply(destination int32, source int32, msgType int32, requestID int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) Error {
	if ipcSend(destination, source, msgType, requestID, arg0, arg1, arg2, arg3) != 0 {
		return ErrHostCallFailed
	}
	return ErrOK
}

// CreateEndpoint allocates a new message endpoint (for servers).
func (ipcAPI) CreateEndpoint() (int32, Error) {
	ep := ipcCreateEndpoint()
	if ep < 0 {
		return -1, ErrNotAvailable
	}
	return ep, ErrOK
}

// File is an open file, holding the FS manager's client-side descriptor. It is a
// value type: copying it copies the descriptor, and only Close releases it.
type File struct {
	fd int32
}

// FileStat is the result of Stat: Size is the file length in bytes, Mode carries
// only the SIFREG / SIFDIR type bits.
type FileStat struct {
	Size int32
	Mode int32
}

type fsAPI struct{}

var fs = fsAPI{}

// RequestAsync submits one filesystem protocol request without blocking. The
// caller owns request and any transfer buffer referenced by arg2/arg3 until
// the returned future settles; replyEndpoint must be the EventLoop endpoint.
func (fsAPI) RequestAsync(loop *EventLoop, request *FSRequest, replyEndpoint int32, msgType int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) (*Future, int32, Error) {
	endpoint := fsEndpoint()
	if endpoint < 0 || replyEndpoint < 0 || loop == nil || request == nil {
		return nil, 0, ErrNotAvailable
	}
	request.Init()
	future, requestID := request.Send(loop, endpoint, replyEndpoint, msgType, arg0, arg1, arg2, arg3)
	if future == nil {
		return nil, 0, ErrHostCallFailed
	}
	return future, requestID, ErrOK
}

type stagedPath struct {
	bid     int32
	b1      int32
	pathLen int
}

type borrowedBuffer struct {
	bid int32
	b1  int32
}

func borrowFSBuffer(size int32) (borrowedBuffer, Error) {
	bid := xferBufferAcquire(size)
	if bid < 0 {
		return borrowedBuffer{}, ErrNotAvailable
	}
	b1 := xferBufferBorrow(fsEndpoint(), bid, xferGrantRW)
	if b1 < 0 {
		_ = xferBufferRelease(bid)
		return borrowedBuffer{}, ErrHostCallFailed
	}
	return borrowedBuffer{bid: bid, b1: b1}, ErrOK
}

func stagePath(path string) (stagedPath, Error) {
	pathLen := len(path)
	maxBuffer := fsBufferSize()
	var pathBuf [256]byte

	if pathLen == 0 {
		return stagedPath{}, ErrInvalidArgument
	}
	if maxBuffer <= 0 {
		return stagedPath{}, ErrNotAvailable
	}
	if pathLen+1 > len(pathBuf) {
		return stagedPath{}, ErrNameTooLong
	}
	if pathLen+1 > int(maxBuffer) {
		return stagedPath{}, ErrBufferTooSmall
	}

	copy(pathBuf[:], path)
	pathBuf[pathLen] = 0

	xfer, err := borrowFSBuffer(int32(pathLen + 1))
	if err != ErrOK {
		return stagedPath{}, err
	}
	if fsBufferWrite(xfer.bid, uint32(uintptr(unsafe.Pointer(&pathBuf[0]))), uint32(pathLen+1), 0) != 0 {
		_ = xferBufferRelease(xfer.bid)
		return stagedPath{}, ErrHostCallFailed
	}
	return stagedPath{bid: xfer.bid, b1: xfer.b1, pathLen: pathLen}, ErrOK
}

type startupAPI struct{}

func rawWriteString(s string) Error {
	if len(s) == 0 {
		return ErrOK
	}
	ptr := unsafe.StringData(s)
	if consoleWrite(uint32(uintptr(unsafe.Pointer(ptr))), uint32(len(s))) != 0 {
		return ErrHostCallFailed
	}
	return ErrOK
}

func rawWriteBytes(b []byte) Error {
	if len(b) == 0 {
		return ErrOK
	}
	if consoleWrite(uint32(uintptr(unsafe.Pointer(&b[0]))), uint32(len(b))) != 0 {
		return ErrHostCallFailed
	}
	return ErrOK
}

// Arg is the legacy accessor: index 0 is the process-manager endpoint, and
// 1..3 are 0.
//
// The four wasmos_main entry-arg registers this once returned are dead —
// pm_apply_entry_bindings (process_manager_spawn.c) passes zeros in all four —
// so index 0 is served from spawn-info instead, matching the C, Zig and
// AssemblyScript ports. Prefer ProcEndpoint.
func (startupAPI) Arg(index int) int32 {
	if index == 0 {
		return int32(gSpawnInfo.procEndpoint)
	}
	return 0
}

// ProcEndpoint returns the IPC endpoint of the process manager, for spawn/exit
// protocol requests. 0 when no spawn info was loaded.
func (startupAPI) ProcEndpoint() int32 {
	return int32(gSpawnInfo.procEndpoint)
}

// TTY returns the id of the controlling TTY the process manager allocated, 0
// when none was allocated or no spawn info was loaded.
func (startupAPI) TTY() int32 {
	return int32(gSpawnInfo.tty)
}

// ModuleCount returns the number of boot modules in this process's boot list.
func (startupAPI) ModuleCount() uint32 {
	return gSpawnInfo.moduleCount
}

// ModuleIndex returns this module's index in that boot list, 0 when not
// applicable.
func (startupAPI) ModuleIndex() uint32 {
	return gSpawnInfo.moduleIndex
}

// Available reports whether a spawn-info record was loaded and validated for
// this process.
func (startupAPI) Available() bool {
	return gSpawnInfo.magic == spawnInfoMagic
}

// main exists only to satisfy the Go toolchain: a WASMOS guest is entered
// through the wasmos_main export below, never through this function.
func main() {}

// runtimeInitialize is the TinyGo runtime's reactor initialisation, its
// _initialize export (runtime.wasmEntryReactor): it starts the heap at
// __heap_base and runs the package initialisers that TinyGo could not evaluate
// at build time. The process manager enters the module at wasmos_main and
// never calls _initialize, so wasmos_main runs it once, before any Go
// allocation.
//
//export _initialize
func runtimeInitialize()

// wasmos_main is the entry point the process manager calls instead of _start.
//
// It initialises the Go runtime, loads the spawn-info header and argv blob,
// calls the application's Main with the parsed arguments, and reports Main's
// return value to the process manager. Takes no arguments: every startup value comes from spawn-info.
// proc_exit does not return, so the trailing return is unreachable in a live
// process.
//
//export wasmos_main
func wasmos_main() int32 {
	runtimeInitialize()
	loadSpawnInfo()
	parseCLIArgs()
	rc := Main(gCLIArgs[:gCLIArgc])
	procExit(rc)
	return rc
}

func ensureFSReplyEndpoint() (int32, Error) {
	if fsReplyEndpoint >= 0 {
		return fsReplyEndpoint, ErrOK
	}
	endpoint := ipcCreateEndpoint()
	if endpoint < 0 {
		return -1, ErrNotAvailable
	}
	fsReplyEndpoint = endpoint
	return endpoint, ErrOK
}

func nextFSRequestID() int32 {
	requestID := fsRequestID
	fsRequestID++
	if fsRequestID < 1 {
		fsRequestID = 1
	}
	return requestID
}

// fsRequest is fsExchange returning the answer's arg0 and arg1, which is all
// most requests carry back.
func fsRequest(msgType int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) (int32, int32, Error) {
	reply, err := fsExchange(msgType, arg0, arg1, arg2, arg3)
	if err != ErrOK {
		return -1, 0, err
	}
	return reply.Arg0, reply.Arg1, ErrOK
}

// fsExchange sends one request to fs-manager and returns its FS_IPC_RESP
// whole. An FS_IPC_ERROR returns the packed code it carries;
// WASMOS_ERR_FS_CLIENT_INFLIGHT is retried up to fsInflightRetryLimit times
// (docs/architecture/33-completion-ports.md, "Plain IPC") and every other code,
// WASMOS_ERR_FS_BUSY included, is final; any other reply is ErrBadResponse.
//
// TODO(#139): a synchronous exchange: the call blocks in a receive on the
// reply endpoint until fs-manager answers, so a caller with an event loop of
// its own stops serving it meanwhile, and an fs-manager that ends with the
// request outstanding leaves the call waiting (the endpoint does not await it).
// libc's file calls and the AssemblyScript binding wait on a loop instead.
func fsExchange(msgType int32, arg0 int32, arg1 int32, arg2 int32, arg3 int32) (IPCReply, Error) {
	endpoint := fsEndpoint()
	if endpoint < 0 {
		return IPCReply{}, ErrNotAvailable
	}

	replyEndpoint, err := ensureFSReplyEndpoint()
	if err != ErrOK {
		return IPCReply{}, err
	}

	for inflightTries := 1; ; inflightTries++ {
		requestID := nextFSRequestID()
		if ipcSend(endpoint, replyEndpoint, msgType, requestID, arg0, arg1, arg2, arg3) != 0 {
			return IPCReply{}, ErrHostCallFailed
		}
		// A reply carrying another request's id is a leftover from a call that
		// already returned; it is dropped and the wait goes on.
		var reply IPCReply
		for {
			reply, err = ipc.Recv(replyEndpoint)
			if err != ErrOK {
				return IPCReply{}, err
			}
			if reply.RequestID == requestID {
				break
			}
		}
		code := reply.Arg0
		if reply.Type == fsIPCResp {
			return reply, ErrOK
		}
		if reply.Type != fsIPCError || code >= 0 {
			return IPCReply{}, ErrBadResponse
		}
		// CLIENT_INFLIGHT says nothing about the request: this context already
		// has 16 plain-IPC requests in flight at fs-manager. The process yields
		// so one of them can be answered, and the request goes again.
		if code == WASMOS_ERR_FS_CLIENT_INFLIGHT && inflightTries < fsInflightRetryLimit {
			_ = threadYield()
			continue
		}
		return IPCReply{}, Error(code)
	}
}

// WriteString writes s verbatim to the console. No newline is added, an empty
// string is a no-op success, and ErrHostCallFailed means the console write was
// refused.
func (stdAPI) WriteString(s string) Error {
	return rawWriteString(s)
}

// WriteBytes writes b verbatim to the console; see WriteString.
func (stdAPI) WriteBytes(b []byte) Error {
	return rawWriteBytes(b)
}

// Puts is identical to WriteString: the trailing newline C's puts adds is not
// added here.
func (stdAPI) Puts(s string) Error {
	return rawWriteString(s)
}

// Println writes s followed by a newline. The concatenation allocates, so a hot
// loop is better served by WriteString.
func (stdAPI) Println(s string) Error {
	return rawWriteString(s + "\n")
}

// Printf writes s verbatim: this port does no formatting and takes no format
// arguments. The name is kept for parity with the other language ports; use
// Go's own string formatting to build s.
func (stdAPI) Printf(s string) Error {
	return rawWriteString(s)
}

// ReadLine reads console bytes into buffer up to and including the first
// newline, NUL-terminates them, and returns the byte count excluding the NUL.
//
// The newline, when one arrived, is part of the count. Reads stop as soon as the
// console has no byte ready, so a short return is normal and does not mean end
// of input; this does not park until a full line exists. A buffer shorter than
// two bytes is ErrInvalidArgument, a full buffer ends the read with the
// terminator in the last byte, and a host-call failure clears buffer[0] and
// returns (0, ErrHostCallFailed).
func (stdAPI) ReadLine(buffer []byte) (int, Error) {
	if len(buffer) <= 1 {
		return 0, ErrInvalidArgument
	}
	pos := 0
	for pos+1 < len(buffer) {
		got := consoleRead(uint32(uintptr(unsafe.Pointer(&buffer[pos]))), 1)
		if got < 0 {
			buffer[0] = 0
			return 0, ErrHostCallFailed
		}
		if got == 0 {
			break
		}
		pos++
		if buffer[pos-1] == '\n' {
			break
		}
	}
	buffer[pos] = 0
	return pos, ErrOK
}

// Invalid returns a File carrying the sentinel descriptor -1, the value the
// open helpers return alongside a failure. The receiver is ignored, so it can be
// called on any File value.
func (File) Invalid() File {
	return File{fd: -1}
}

// Read reads up to len(buffer) bytes at the file's current offset and returns
// how many were stored.
//
// It loops over transfer-buffer-sized chunks, so a short reply ends the read: 0
// means end of file, and a value below len(buffer) is not an error. An empty
// buffer is a 0-byte success that issues no request. On failure the count read
// so far is returned along with the error, and the transfer buffer is released
// on every path, which also revokes the FS manager's borrow.
func (f File) Read(buffer []byte) (int, Error) {
	if len(buffer) == 0 {
		return 0, ErrOK
	}

	maxBuffer := fsBufferSize()
	if maxBuffer <= 0 {
		return 0, ErrNotAvailable
	}
	xfer, err := borrowFSBuffer(maxBuffer)
	if err != ErrOK {
		return 0, err
	}
	defer xferBufferRelease(xfer.bid)

	done := 0
	for done < len(buffer) {
		remaining := len(buffer) - done
		chunkLen := remaining
		if chunkLen > int(maxBuffer) {
			chunkLen = int(maxBuffer)
		}

		chunkRead, _, err := fsRequest(fsIPCReadReq, f.fd, int32(chunkLen), xfer.bid, xfer.b1)
		if err != ErrOK {
			return done, err
		}
		if chunkRead < 0 {
			return done, ErrBadResponse
		}
		if chunkRead == 0 {
			break
		}
		if chunkRead > maxBuffer || int(chunkRead) > chunkLen {
			return done, ErrBadResponse
		}
		if fsBufferCopy(xfer.bid, uint32(uintptr(unsafe.Pointer(&buffer[done]))), uint32(chunkRead), 0) != 0 {
			return done, ErrHostCallFailed
		}
		done += int(chunkRead)
		if int(chunkRead) != chunkLen {
			break
		}
	}

	return done, ErrOK
}

// Close releases the descriptor at the FS manager. A refusal fails with its
// WASMOS_ERR_FS_* code and the status word of a successful response is ignored; the
// File value itself is unchanged, so closing twice sends a second request.
func (f File) Close() Error {
	_, _, err := fsRequest(fsIPCCloseReq, f.fd, 0, 0, 0)
	return err
}

// Write writes buffer at the file's current offset and returns how many bytes
// the FS manager accepted.
//
// Chunked like Read: a chunk only partially accepted ends the loop, so a short
// return is a real short write rather than an error. An empty buffer is a 0-byte
// success that issues no request.
func (f File) Write(buffer []byte) (int, Error) {
	if len(buffer) == 0 {
		return 0, ErrOK
	}

	maxBuffer := fsBufferSize()
	if maxBuffer <= 0 {
		return 0, ErrNotAvailable
	}
	xfer, err := borrowFSBuffer(maxBuffer)
	if err != ErrOK {
		return 0, err
	}
	defer xferBufferRelease(xfer.bid)

	done := 0
	for done < len(buffer) {
		chunkLen := len(buffer) - done
		if chunkLen > int(maxBuffer) {
			chunkLen = int(maxBuffer)
		}
		if fsBufferWrite(xfer.bid, uint32(uintptr(unsafe.Pointer(&buffer[done]))), uint32(chunkLen), 0) != 0 {
			return done, ErrHostCallFailed
		}
		chunkWritten, _, err := fsRequest(fsIPCWriteReq, f.fd, int32(chunkLen), xfer.bid, xfer.b1)
		if err != ErrOK {
			return done, err
		}
		if chunkWritten < 0 || int(chunkWritten) > chunkLen {
			return done, ErrBadResponse
		}
		done += int(chunkWritten)
		if chunkWritten == 0 || int(chunkWritten) != chunkLen {
			break
		}
	}

	return done, ErrOK
}

// Seek moves the file offset to offset bytes from the SeekSet / SeekCur /
// SeekEnd origin and returns the new absolute offset. A target outside
// [0, size] is refused by the backend with WASMOS_ERR_FS_RANGE;
// seeking past the end does not extend the file.
func (f File) Seek(offset int32, whence int32) (int32, Error) {
	position, _, err := fsRequest(fsIPCSeekReq, f.fd, offset, whence, 0)
	if err != ErrOK {
		return -1, err
	}
	if position < 0 {
		return -1, ErrBadResponse
	}
	return position, ErrOK
}

func (fsAPI) openWithFlags(path string, flags int32) (File, Error) {
	staged, err := stagePath(path)
	if err != ErrOK {
		return File{fd: -1}, err
	}
	defer xferBufferRelease(staged.bid)

	fd, _, err := fsRequest(fsIPCOpenReq, int32(staged.pathLen), flags, staged.bid, staged.b1)
	if err != ErrOK {
		return File{fd: -1}, err
	}
	if fd < 0 {
		return File{fd: -1}, ErrBadResponse
	}
	return File{fd: fd}, ErrOK
}

// OpenRead opens an existing file for reading. path must be non-empty and
// shorter than 256 bytes including its NUL. A missing file fails with
// WASMOS_ERR_FS_NOT_FOUND.
func (api fsAPI) OpenRead(path string) (File, Error) {
	return api.openWithFlags(path, O_RDONLY)
}

// OpenWrite opens an existing file for writing at offset 0 without truncating
// it. It does not create the file.
func (api fsAPI) OpenWrite(path string) (File, Error) {
	return api.openWithFlags(path, O_WRONLY)
}

// Create opens path for writing, creating it if needed and truncating it to zero
// length.
func (api fsAPI) Create(path string) (File, Error) {
	return api.openWithFlags(path, O_WRONLY|O_CREAT|O_TRUNC)
}

// OpenAppend opens path for writing, creating it if needed and positioning
// writes at the end.
func (api fsAPI) OpenAppend(path string) (File, Error) {
	return api.openWithFlags(path, O_WRONLY|O_CREAT|O_APPEND)
}

// Stat returns the size and file-type bits of path without opening it,
// following a link at any component. A missing path fails with
// WASMOS_ERR_FS_NOT_FOUND.
func (fsAPI) Stat(path string) (FileStat, Error) {
	return statFlags(path, 0)
}

// Lstat is Stat reporting a symbolic link named by the last component itself:
// Mode SIFLNK, Size the target's length.
func (fsAPI) Lstat(path string) (FileStat, Error) {
	return statFlags(path, fsPathNoFollow)
}

func statFlags(path string, flags int32) (FileStat, Error) {
	staged, err := stagePath(path)
	if err != ErrOK {
		return FileStat{}, err
	}
	defer xferBufferRelease(staged.bid)

	size, mode, err := fsRequest(fsIPCStatReq, int32(staged.pathLen), flags, staged.bid, staged.b1)
	if err != ErrOK {
		return FileStat{}, err
	}
	if size < 0 {
		return FileStat{}, ErrBadResponse
	}
	return FileStat{Size: size, Mode: mode & SIFMT}, ErrOK
}

// Symlink creates a symbolic link at linkPath holding target verbatim. The
// target need not exist. An existing entry at linkPath fails with
// WASMOS_ERR_FS_EXISTS, a filesystem with no links (FAT) with
// WASMOS_ERR_FS_UNSUPPORTED.
func (fsAPI) Symlink(target string, linkPath string) Error {
	if len(target) == 0 || len(linkPath) == 0 {
		return ErrInvalidArgument
	}
	maxBuffer := fsBufferSize()
	if maxBuffer <= 0 {
		return ErrNotAvailable
	}
	// The link path at 0 and the target at len(linkPath)+1, each
	// NUL-terminated: FS_IPC_SYMLINK_REQ's layout.
	total := len(linkPath) + len(target) + 2
	if total > int(maxBuffer) {
		return ErrBufferTooSmall
	}
	staged := make([]byte, total)
	copy(staged, linkPath)
	copy(staged[len(linkPath)+1:], target)
	xfer, err := borrowFSBuffer(int32(total))
	if err != ErrOK {
		return err
	}
	defer xferBufferRelease(xfer.bid)
	if fsBufferWrite(xfer.bid, uint32(uintptr(unsafe.Pointer(&staged[0]))), uint32(total), 0) != 0 {
		return ErrHostCallFailed
	}
	_, _, err = fsRequest(fsIPCSymlinkReq, int32(len(linkPath)), int32(len(target)), xfer.bid, xfer.b1)
	return err
}

// ReadLink copies the target of the symbolic link path into buffer, at most
// len(buffer) bytes and with no NUL appended, and returns how many were copied.
// A path whose last component is not a link fails with WASMOS_ERR_FS_NOT_SYMLINK.
func (fsAPI) ReadLink(path string, buffer []byte) (int, Error) {
	if len(path) == 0 || len(buffer) == 0 {
		return 0, ErrInvalidArgument
	}
	capacity := fsBufferSize()
	if capacity <= 0 {
		return 0, ErrNotAvailable
	}
	if len(path)+1 > int(capacity) {
		return 0, ErrBufferTooSmall
	}
	staged := make([]byte, len(path)+1)
	copy(staged, path)
	// One buffer of the full transfer size carries the path in and the target
	// out, so every target fs-manager can resolve fits.
	xfer, err := borrowFSBuffer(capacity)
	if err != ErrOK {
		return 0, err
	}
	defer xferBufferRelease(xfer.bid)
	if fsBufferWrite(xfer.bid, uint32(uintptr(unsafe.Pointer(&staged[0]))), uint32(len(staged)), 0) != 0 {
		return 0, ErrHostCallFailed
	}
	n, _, err := fsRequest(fsIPCReadlinkReq, int32(len(path)), capacity, xfer.bid, xfer.b1)
	if err != ErrOK {
		return 0, err
	}
	if n < 0 || n > capacity {
		return 0, ErrBadResponse
	}
	take := int(n)
	if take > len(buffer) {
		take = len(buffer)
	}
	if take > 0 && fsBufferCopy(xfer.bid, uint32(uintptr(unsafe.Pointer(&buffer[0]))), uint32(take), 0) != 0 {
		return 0, ErrHostCallFailed
	}
	return take, ErrOK
}

// Unlink removes a file. A refusal by the backend (missing file, directory,
// read-only mount) fails with its WASMOS_ERR_FS_* code; the status word of a
// successful response is not inspected.
func (fsAPI) Unlink(path string) Error {
	staged, err := stagePath(path)
	if err != ErrOK {
		return err
	}
	defer xferBufferRelease(staged.bid)
	_, _, err = fsRequest(fsIPCUnlinkReq, int32(staged.pathLen), 0, staged.bid, staged.b1)
	return err
}

// Mkdir creates a directory. It reports failure the same way as Unlink.
func (fsAPI) Mkdir(path string) Error {
	staged, err := stagePath(path)
	if err != ErrOK {
		return err
	}
	defer xferBufferRelease(staged.bid)
	_, _, err = fsRequest(fsIPCMkdirReq, int32(staged.pathLen), 0, staged.bid, staged.b1)
	return err
}

// Rmdir removes a directory. It reports failure the same way as Unlink.
func (fsAPI) Rmdir(path string) Error {
	staged, err := stagePath(path)
	if err != ErrOK {
		return err
	}
	defer xferBufferRelease(staged.bid)
	_, _, err = fsRequest(fsIPCRmdirReq, int32(staged.pathLen), 0, staged.bid, staged.b1)
	return err
}

// readDirChunk is the capacity of each READDIR request: a listing larger than
// it is read in several, so a call costs a buffer this size rather than the
// whole transfer-buffer capacity.
const readDirChunk = 4096

// ReadDir lists the current directory into buffer as a NUL-terminated text blob
// and returns its length excluding the terminator: one line per entry, the name
// followed by "/" for a directory or "/@" for a symbolic link, then '\n'.
//
// The listing is written by the filesystem into a buffer this call owns and
// lends fs-manager WRITE (READDIR, docs/architecture/18-filesystem-stack.md):
// arg0 = the cursor, arg1 = the capacity, arg2 = the buffer, arg3 = the grant.
// Each answer carries whole lines -- arg1 = bytes, arg3 = the cursor to go on
// from, 0 at the end -- and a listing longer than one chunk takes several
// requests. A buffer too small is filled, terminated and returned truncated,
// possibly inside a line; the rest of the listing is not asked for.
func (fsAPI) ReadDir(buffer []byte) (int, Error) {
	if len(buffer) == 0 {
		return 0, ErrNotAvailable
	}
	chunk := fsBufferSize()
	if chunk <= 0 {
		return 0, ErrNotAvailable
	}
	if chunk > readDirChunk {
		chunk = readDirChunk
	}
	lent, err := borrowFSBuffer(chunk)
	if err != ErrOK {
		return 0, err
	}
	defer xferBufferRelease(lent.bid)

	done := 0
	cursor := int32(0)
	for {
		reply, err := fsExchange(fsIPCReaddirReq, cursor, chunk, lent.bid, lent.b1)
		if err != ErrOK {
			return 0, err
		}
		size := reply.Arg1
		next := reply.Arg3
		if size < 0 || size > chunk || next < 0 {
			return 0, ErrBadResponse
		}
		take := int(size)
		if room := len(buffer) - 1 - done; take > room {
			take = room
		}
		if take > 0 && fsBufferCopy(lent.bid, uint32(uintptr(unsafe.Pointer(&buffer[done]))), uint32(take), 0) != 0 {
			return 0, ErrHostCallFailed
		}
		done += take
		if next == 0 || done == len(buffer)-1 {
			break
		}
		cursor = next
	}
	buffer[done] = 0
	return done, ErrOK
}

// The completion-channel records both sides read and write in shared memory,
// field for field as wasmos/chan.h declares them
// (docs/architecture/33-completion-ports.md, "Records"). Every field is 4-byte
// aligned at its natural offset, so the Go layout is the C one; the array
// types below fail to compile if a size drifts. The library itself is the C
// core (src/libsys/common/chan.c).
const (
	ChanOpenMagic      = 0x4E414843 // 'CHAN', little-endian
	ChanOpenVersion    = 1
	ChanOpenBytes      = 80
	ChanClose          = 0xFFFFFFFF // the close record's and acknowledgement's opcode
	ChanResultInline   = 0
	ChanResultSlice    = 1
	ChanResultAttached = 2
)

// ChanRequest is one submission record's header (wasmos_chan_request_t),
// followed in its ring record by Length payload bytes.
type ChanRequest struct {
	Token          uint32
	Opcode         uint32
	Length         uint32
	ResultTarget   uint32
	ResultMax      uint32
	ResultBufferID uint32
	ResultOffset   uint32
}

// ChanCompletion is one completion slot's header (wasmos_chan_completion_t),
// followed in the slot by the channel's inline result bytes.
type ChanCompletion struct {
	Token        uint32
	Opcode       uint32
	Status       int32
	ResultLength uint32
	Reply        [4]uint32
}

// ChanOpen is the open descriptor (wasmos_chan_open_t): the client fills the
// request half, the service the response half, Status last.
type ChanOpen struct {
	Magic            uint32
	Version          uint16
	Bytes            uint16
	Protocol         uint32
	SQBufferID       uint32
	CQBufferID       uint32
	ResultBufferID   uint32
	SQBytes          uint32
	CQEntries        uint32
	InlineBytes      uint32
	MaxRequest       uint32
	ResultBytes      uint32
	ClientDoorbell   uint32
	Status           int32
	ServiceDoorbell  uint32
	LimitSQBytes     uint32
	LimitCQEntries   uint32
	LimitInlineBytes uint32
	LimitMaxRequest  uint32
	LimitResultBytes uint32
	LimitChannels    uint32
}

var _ [28 - unsafe.Sizeof(ChanRequest{})]byte
var _ [unsafe.Sizeof(ChanRequest{}) - 28]byte
var _ [32 - unsafe.Sizeof(ChanCompletion{})]byte
var _ [unsafe.Sizeof(ChanCompletion{}) - 32]byte
var _ [ChanOpenBytes - unsafe.Sizeof(ChanOpen{})]byte
var _ [unsafe.Sizeof(ChanOpen{}) - ChanOpenBytes]byte

// FsPathReq is the SQ payload of OPEN, STAT, UNLINK, MKDIR, RMDIR, RENAME,
// SYMLINK, CHDIR, READLINK and READ_PATH on an fs channel
// (wasmos_fs_path_req_t), followed by PathLen path bytes; RENAME and SYMLINK
// add a NUL and SecondLen bytes.
type FsPathReq struct {
	PathLen       uint32 // 0 < PathLen < FSMGR_PATH_MAX; CHDIR: 0 names the root
	Flags         uint32 // OPEN: O_*; STAT: FS_PATH_NOFOLLOW; else 0
	SecondLen     uint32 // RENAME, SYMLINK; else 0
	OpenerContext uint32 // client hop: 0; backend hop, OPEN: the client's context
}

// FsFdReq is the SQ payload of READ, SEEK and CLOSE (wasmos_fs_fd_req_t). A
// READ's count is the request's result_max.
type FsFdReq struct {
	Fd       uint32
	Arg1     uint32 // SEEK: FS_IPC_SEEK_REQ's arg1; else 0
	Arg2     uint32 // SEEK: FS_IPC_SEEK_REQ's arg2; else 0
	Reserved uint32
}

// FsWriteReq is the SQ payload of WRITE (wasmos_fs_write_req_t), followed by
// Length bytes when DataBufferID is 0.
type FsWriteReq struct {
	Fd           uint32
	Length       uint32
	DataBufferID uint32 // 0: the bytes follow; else a buffer lent READ to the receiver
	DataOffset   uint32
}

// FsReaddirReq is the SQ payload of READDIR (wasmos_fs_readdir_req_t): client
// hop PathLen 0 (the working directory); backend hop followed by the
// mount-relative path.
type FsReaddirReq struct {
	Cursor  uint32
	PathLen uint32
}

var _ [16 - unsafe.Sizeof(FsPathReq{})]byte
var _ [unsafe.Sizeof(FsPathReq{}) - 16]byte
var _ [16 - unsafe.Sizeof(FsFdReq{})]byte
var _ [unsafe.Sizeof(FsFdReq{}) - 16]byte
var _ [16 - unsafe.Sizeof(FsWriteReq{})]byte
var _ [unsafe.Sizeof(FsWriteReq{}) - 16]byte
var _ [8 - unsafe.Sizeof(FsReaddirReq{})]byte
var _ [unsafe.Sizeof(FsReaddirReq{}) - 8]byte
