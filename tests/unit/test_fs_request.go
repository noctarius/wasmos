// test_fs_request.go - the synchronous filesystem calls of the Go binding
// (src/libc/go/wasmos.go), on wasm32 under tests/unit/go/run_go_test.mjs,
// against fs_call_fake.c, a recording stand-in for the libsys fs layer's
// synchronous fs client (wasmos/libsys.h, "The synchronous fs client") built
// into the module in place of fs_wasm.c. Each call checks the request record
// the binding hands the client and how it reads the client's answer.
//
// Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
// ErrBadResponse, so a caller could not tell NOT_FOUND from NOT_DIR or a
// protocol fault. A failed request returns the packed code the client
// reports, WASMOS_ERR_FS_BUSY included, after one call.
//
// Regression: #1062 -- the binding sent each request as a message into
// fs-manager's IPC queue, and a full queue refused it. Every call is one
// request of the synchronous fs client, which submits it on the fs channel of
// libc's private loop (docs/architecture/33-completion-ports.md, "First User:
// fs-manager"); the binding sends no message of its own (ipc_sends).
//
// Each case returns 0 or a marker; runTests returns the first non-zero.

package main

import "unsafe"

func Main(args []string) int32 { return 0 }

//go:wasmimport wasmos_test ipc_sends
func ipcSends() int32

//export fsfake_answer
//go:noescape
func fsfakeAnswer(status int32, r0 int32, r1 int32, r2 int32, r3 int32, result unsafe.Pointer, length uint32)

//export fsfake_calls
func fsfakeCalls() uint32

//export fsfake_dir
//go:noescape
func fsfakeDir(lines unsafe.Pointer, length uint32)

//export fsfake_last_opcode
func fsfakeLastOpcode() uint32

//export fsfake_last_length
func fsfakeLastLength() uint32

//export fsfake_last_result_max
func fsfakeLastResultMax() uint32

//export fsfake_last_record_word
func fsfakeLastRecordWord(index uint32) uint32

//export fsfake_last_record_byte
func fsfakeLastRecordByte(index uint32) uint32

var result [16]byte

func answer(status int32, r0 int32, r1 int32, r3 int32, bytes string) {
	n := copy(result[:], bytes)
	fsfakeAnswer(status, r0, r1, 0, r3, unsafe.Pointer(&result[0]), uint32(n))
}

// recordIs reports whether the last record is the path request header
// {pathLen, flags, secondLen, 0} followed by tail.
func recordIs(pathLen uint32, flags uint32, secondLen uint32, tail string) bool {
	if fsfakeLastLength() != uint32(16+len(tail)) || fsfakeLastRecordWord(0) != pathLen ||
		fsfakeLastRecordWord(1) != flags || fsfakeLastRecordWord(2) != secondLen ||
		fsfakeLastRecordWord(3) != 0 {
		return false
	}
	for i := 0; i < len(tail); i++ {
		if fsfakeLastRecordByte(uint32(16+i)) != uint32(tail[i]) {
			return false
		}
	}
	return true
}

var buffer [64]byte

var dirLines = [...]byte{'a', 'l', 'p', 'h', 'a', '\n', 'b', 'r', 'a', 'v', 'o', '\n',
	'c', 'h', 'a', 'r', 'l', 'i', 'e', '\n'}

//go:wasmexport runTests
func runTests() int32 {
	_ = fsfakeCalls()

	// A failure carries the client's code.
	answer(WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0, "")
	if err := fs.Mkdir("/a"); int32(err) != WASMOS_ERR_FS_NOT_FOUND {
		return 1
	}
	if fsfakeLastOpcode() != uint32(fsIPCMkdirReq) || !recordIs(2, 0, 0, "/a") {
		return 2
	}

	// BUSY is final: one call.
	_ = fsfakeCalls()
	answer(WASMOS_ERR_FS_BUSY, 0, 0, 0, "")
	if err := fs.Mkdir("/a"); int32(err) != WASMOS_ERR_FS_BUSY {
		return 3
	}
	if fsfakeCalls() != 1 {
		return 4
	}

	// A read asks for what its buffer holds; a short count ends it.
	answer(0, 10, 0, 0, "0123456789")
	f := File{fd: 7}
	if n, err := f.Read(buffer[:]); err != ErrOK || n != 10 || string(buffer[:10]) != "0123456789" {
		return 5
	}
	if fsfakeLastOpcode() != uint32(fsIPCReadReq) || fsfakeLastResultMax() != 64 ||
		fsfakeLastRecordWord(0) != 7 || fsfakeLastLength() != 16 {
		return 6
	}

	// A write that takes less goes on from there.
	_ = fsfakeCalls()
	answer(0, 400, 0, 0, "")
	var data [1000]byte
	if n, err := f.Write(data[:]); err != ErrOK || n != 1000 {
		return 7
	}
	if fsfakeCalls() != 2 || fsfakeLastLength() != 600 || fsfakeLastRecordWord(0) != 7 {
		return 8
	}

	// SEEK carries its offset and whence and returns the new position.
	answer(0, 42, 0, 0, "")
	if pos, err := f.Seek(10, SeekCur); err != ErrOK || pos != 42 {
		return 9
	}
	if fsfakeLastOpcode() != uint32(fsIPCSeekReq) || fsfakeLastRecordWord(1) != 10 ||
		fsfakeLastRecordWord(2) != uint32(SeekCur) {
		return 10
	}

	// SYMLINK carries the link path, a NUL and the target.
	if err := fs.Symlink("/target", "/l"); err != ErrOK {
		return 11
	}
	if fsfakeLastOpcode() != uint32(fsIPCSymlinkReq) || !recordIs(2, 0, 7, "/l\x00/target") {
		return 12
	}

	// LSTAT asks not to follow the link and keeps only the type bits.
	answer(0, 7, SIFLNK|0x1FF, 0, "")
	if st, err := fs.Lstat("/l"); err != ErrOK || st.Size != 7 || st.Mode != SIFLNK {
		return 13
	}
	if !recordIs(2, uint32(fsPathNoFollow), 0, "/l") {
		return 14
	}

	// READLINK asks for the whole target and truncates it to the buffer.
	answer(0, 7, 0, 0, "/target")
	if n, err := fs.ReadLink("/l", buffer[:4]); err != ErrOK || n != 4 || string(buffer[:4]) != "/tar" {
		return 15
	}
	if fsfakeLastResultMax() != 1024 {
		return 16
	}

	// READDIR follows the cursor into the rest of the buffer.
	answer(0, 0, 7, 9, "a\nbin/\n")
	answer(0, 0, 4, 0, "c/@\n")
	if n, err := fs.ReadDir(buffer[:]); err != ErrOK || n != 11 || string(buffer[:12]) != "a\nbin/\nc/@\n\x00" {
		return 17
	}
	if fsfakeLastOpcode() != uint32(fsIPCReaddirReq) || fsfakeLastRecordWord(0) != 9 ||
		fsfakeLastLength() != 8 || fsfakeLastResultMax() != 63-7 {
		return 18
	}

	// fs-manager's end is the client's code.
	answer(WASMOS_PEER_GONE, 0, 0, 0, "")
	if _, err := fs.Stat("/data"); int32(err) != WASMOS_PEER_GONE {
		return 19
	}

	// A listing longer than the buffer keeps the whole lines that fit: the
	// chunk whose room takes not even the next line is refused
	// FS_SPAN_TOO_SMALL, which ends the listing; a buffer that takes no
	// line is the refusal.
	fsfakeDir(unsafe.Pointer(&dirLines[0]), uint32(len(dirLines)))
	if n, err := fs.ReadDir(buffer[:16]); err != ErrOK || n != 12 || string(buffer[:13]) != "alpha\nbravo\n\x00" {
		return 21
	}
	if n, err := fs.ReadDir(buffer[:]); err != ErrOK || n != 20 {
		return 22
	}
	if _, err := fs.ReadDir(buffer[:4]); int32(err) != WASMOS_ERR_FS_SPAN_TOO_SMALL {
		return 23
	}

	if ipcSends() != 0 {
		return 20
	}
	return 0
}
