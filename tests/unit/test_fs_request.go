// test_fs_request.go - the FS request path of the Go binding
// (src/libc/go/wasmos.go), on wasm32 under tests/unit/go/run_go_test.mjs,
// whose fake fs-manager on FS_ENDPOINT answers a CLOSE according to the fd it
// names.
//
// Regression: #653 -- every reply other than FS_IPC_RESP surfaced as
// ErrBadResponse, so a caller could not tell NOT_FOUND from NOT_DIR or a
// protocol fault, and fs-manager's retryable answer failed the call at once.
// The C binding (libc_fs_exchange, src/libc/src/unistd.c) retries
// WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code
// (docs/architecture/33-completion-ports.md, "Plain IPC"), and returns every
// other packed code the error reply carries, WASMOS_ERR_FS_BUSY included,
// without a retry; a reply carrying another request's id is a leftover and is
// skipped.
//
// Each case returns 0 or a marker; runTests returns the first non-zero.

package main

// The fds the fake answers differently (run_go_test.mjs).
const (
	fdNotFound       = 1 // an error reply carrying WASMOS_ERR_FS_NOT_FOUND
	fdInflightTwice  = 2 // CLIENT_INFLIGHT twice, then a response
	fdStaleFirst     = 3 // a reply for another request id, then a response
	fdInflightAlways = 4 // CLIENT_INFLIGHT on every send
	fdBusyAlways     = 5 // BUSY on every send
)

func Main(args []string) int32 { return 0 }

//go:wasmimport wasmos_test fs_sends
func fsSends() int32

//go:wasmimport wasmos_test fs_yields
func fsYields() int32

func closeFd(fd int32) Error {
	return File{fd: fd}.Close()
}

//go:wasmexport runTests
func runTests() int32 {
	_, _ = fsSends(), fsYields()

	if err := closeFd(fdNotFound); int32(err) != WASMOS_ERR_FS_NOT_FOUND {
		return 1
	}
	if fsSends() != 1 {
		return 2
	}

	if err := closeFd(fdInflightTwice); err != ErrOK {
		return 3
	}
	if fsSends() != 3 {
		return 4
	}
	if fsYields() < 2 {
		return 5
	}

	if err := closeFd(fdStaleFirst); err != ErrOK {
		return 6
	}
	if fsSends() != 1 {
		return 7
	}

	if err := closeFd(fdInflightAlways); int32(err) != WASMOS_ERR_FS_CLIENT_INFLIGHT {
		return 8
	}
	// 256 tries, as C's WASMOS_SYS_FS_INFLIGHT_RETRY_LIMIT.
	if fsSends() != 256 {
		return 9
	}
	if fsYields() != 255 {
		return 10
	}

	// BUSY is final: one send, no yield, and the call fails with it.
	if err := closeFd(fdBusyAlways); int32(err) != WASMOS_ERR_FS_BUSY {
		return 11
	}
	if fsSends() != 1 {
		return 12
	}
	if fsYields() != 0 {
		return 13
	}
	return 0
}
