// dylink_go - a Go main module that takes the service runtime from
// libsys.wlp and the C library from libc.wlp (docs/architecture/
// 41-dynamic-libraries.md, "Consumers in Other Languages"). It is a
// fixed-layout main module: the libraries are placed in its library region,
// between its shadow stack and its data.
//
// The runtime in libsys.wlp resumes a task and dispatches a continuation whose
// functions are in this module, through the link set's table. libc.wlp
// allocates through the Go runtime's allocator, which this module exports: a
// string libc copies (strdup) lies below a block the Go runtime allocates
// after it, and survives that block's growing the memory.
package main

import "unsafe"

// libc.wlp's strdup, declared with //export so it has the C signature.
//
//export strdup
func cStrdup(s unsafe.Pointer) unsafe.Pointer

// The task, its continuation and the string libc copies are package-level:
// TinyGo hands C a pointer into a fixed array, never into a heap slice.
var (
	runtime  Runtime
	task     Coroutine
	then     Continuation
	steps    uint32
	original = [8]byte{'w', 'a', 's', 'm', 'o', 's', '!', 0}
)

// More than the memory wasm-ld leaves free above the module's data, so the Go
// runtime grows the memory.
const blockSize = 256 << 10

//export wasmos_go_coroutine_resume
func goCoroutineResume(taskID uint32, out *uintptr) int32 {
	steps++
	if steps < 3 {
		return 1
	}
	*out = 7
	return 0
}

func libcAllocatesFromGo() bool {
	copied := cStrdup(unsafe.Pointer(&original[0]))
	if copied == nil {
		return false
	}
	block := make([]byte, blockSize)
	for i := range block {
		block[i] = 0xa5
	}
	if uintptr(copied) >= uintptr(unsafe.Pointer(&block[0])) {
		return false
	}
	seen := (*[8]byte)(copied)
	for i := range original {
		if seen[i] != original[i] {
			return false
		}
	}
	return true
}

func number(v uintptr) string {
	if v == 0 {
		return "0"
	}
	var digits [20]byte
	n := len(digits)
	for v > 0 {
		n--
		digits[n] = byte('0' + v%10)
		v /= 10
	}
	return string(digits[n:])
}

func Main(args []string) int32 {
	runtime.Init()
	done := task.StartTask(&runtime, 1)
	if done == nil {
		return 1
	}
	product := done.ThenGo(&runtime, &then, func(value uintptr) (uintptr, int32) {
		return value * 6, 0
	}, nil)
	if product == nil {
		return 1
	}
	runtime.Run()
	value, _, settled := product.Poll()
	if !settled {
		_ = std.Puts("dylink_go: not settled\n")
		return 1
	}
	heap := "clobbered"
	if libcAllocatesFromGo() {
		heap = "ok"
	}
	_ = std.Puts("dylink_go: " + number(uintptr(steps)) + " " + number(value) + " heap " + heap + "\n")
	return 0
}
