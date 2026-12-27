// WASMOS "hello world" for the Go (TinyGo) guest binding.
//
// Demonstrates console output (std.Puts / std.Printf) and the async filesystem
// API, which is the part worth studying. Each fs.*Async call returns an
// operation whose Then chains the next step and yields a *Future; returning
// that future is what schedules the step. RunAsyncApp drives the chain and
// returns the app's exit status, and returning nil ends it — which is what the
// fail* helpers do after printing their diagnostic.
//
// Unlike the Rust and Zig ports, Go closures can capture, so the fd is carried
// in a closure rather than a global; only the read buffers are package state,
// to keep them off the small guest stack.
//
// The chain reads one byte of /boot/startup.nsh, then creates a file with a
// long (non-8.3) name, writes it, reads it back for comparison, unlinks it, and
// stats the removed path expecting a rejection — CatchGo turns that rejection
// into the success report, and it needs a caller-provided Continuation because
// the runtime does not allocate one.
//
// Preconditions: /boot/startup.nsh must exist and be at least one byte, and the
// working directory must be writable — the test file uses a relative path.
//
// `hello_go listdir` instead creates listEntries directories with
// listNameLen-byte names in the working directory and lists it with
// fs.ReadDir, reporting "listdir: <n> entries, all present: <bool>". The
// listing is larger than one READDIR chunk, so it is read in several requests.
package main

import "unsafe"

const helloPath = "go-long-file-check.txt"

var helloData struct {
	startup [1]byte
	check   [32]byte
	content []byte
}

const (
	listEntries = 48
	listNameLen = 100
)

// listing holds the directory text and listNames the names made; package
// state, off the small guest stack. The guest's GC never frees, so the names
// are built once and compared byte by byte (sameName): a []byte-to-string
// conversion allocates.
var (
	listing   [8192]byte
	listNames [listEntries][listNameLen]byte
)

// statContinuation is the record CatchGo registers on the stat future. It is
// package state because the future settles after fileUnlinked returns, and
// TinyGo keeps a local whose address only reaches C on the stack, where the
// next call reuses it.
var statContinuation Continuation

// sameName reports whether line is exactly name.
func sameName(line []byte, name *[listNameLen]byte) bool {
	if len(line) != listNameLen {
		return false
	}
	for i := range line {
		if line[i] != name[i] {
			return false
		}
	}
	return true
}

// listDir is the listdir mode: make directories "entry-NN-" padded with 'x' to
// listNameLen bytes, list the working directory, and check that each appears
// exactly once as "<name>/" on a line of its own. Returns 0 when all do.
func listDir() int32 {
	for i := 0; i < listEntries; i++ {
		name := &listNames[i]
		copy(name[:], "entry-")
		name[6] = byte('0' + i/10)
		name[7] = byte('0' + i%10)
		name[8] = '-'
		for j := 9; j < listNameLen; j++ {
			name[j] = 'x'
		}
		if err := fs.Mkdir(string(name[:])); err != ErrOK {
			_ = std.Puts("listdir: mkdir failed\n")
			return 1
		}
	}
	n, err := fs.ReadDir(listing[:])
	if err != ErrOK {
		_ = std.Puts("listdir: ReadDir failed\n")
		return 1
	}
	var seen [listEntries]bool
	lines := 0
	found := 0
	start := 0
	for k := 0; k < n; k++ {
		if listing[k] != '\n' {
			continue
		}
		line := listing[start:k]
		start = k + 1
		lines++
		if len(line) != listNameLen+1 || line[listNameLen] != '/' {
			continue
		}
		for i := 0; i < listEntries; i++ {
			if !seen[i] && sameName(line[:listNameLen], &listNames[i]) {
				seen[i] = true
				found++
				break
			}
		}
	}
	all := "false"
	if found == listEntries && lines == listEntries {
		all = "true"
	}
	_ = std.Puts("listdir: " + digit(lines/10) + digit(lines%10) + " entries, all present: " + all + "\n")
	return 0
}

// digit renders a small non-negative count. Only single digits are expected
// here (the argv parser caps at 16 arguments), so anything larger reports "?"
// rather than pulling in a formatter this guest does not otherwise need.
func digit(n int) string {
	if n < 0 || n > 9 {
		return "?"
	}
	return string(rune('0' + n))
}

func failStartup(*AsyncFSOperation) *Future {
	_ = std.Puts("startup.nsh readable: false\n")
	return nil
}

func failWrite(*AsyncFSOperation) *Future {
	_ = std.Puts("long filename write: false\n")
	return nil
}

func failUnlink(*AsyncFSOperation) *Future {
	_ = std.Puts("long filename unlink: false\n")
	return nil
}

func startupOpened(open *AsyncFSOperation) *Future {
	fd := open.Result()
	if fd < 0 {
		return failStartup(open)
	}
	return fs.ReadAsync(fd, helloData.startup[:]).Then(func(read *AsyncFSOperation) *Future {
		if read.Result() != 1 {
			return failStartup(read)
		}
		return fs.CloseAsync(fd).Then(startupClosed)
	})
}

func startupClosed(close *AsyncFSOperation) *Future {
	if close.Result() < 0 {
		return failStartup(close)
	}
	_ = std.Puts("startup.nsh readable: true\n")
	return fs.OpenAsync(helloPath, O_WRONLY|O_CREAT|O_TRUNC).Then(fileCreated)
}

func fileCreated(create *AsyncFSOperation) *Future {
	fd := create.Result()
	if fd < 0 {
		return failWrite(create)
	}
	return fs.WriteAsync(fd, helloData.content).Then(func(write *AsyncFSOperation) *Future {
		if write.Result() != int32(len(helloData.content)) {
			return failWrite(write)
		}
		return fs.CloseAsync(fd).Then(writeClosed)
	})
}

func writeClosed(close *AsyncFSOperation) *Future {
	if close.Result() < 0 {
		return failWrite(close)
	}
	return fs.OpenAsync(helloPath, O_RDONLY).Then(verifyOpened)
}

func verifyOpened(open *AsyncFSOperation) *Future {
	fd := open.Result()
	if fd < 0 {
		return failWrite(open)
	}
	return fs.ReadAsync(fd, helloData.check[:]).Then(func(read *AsyncFSOperation) *Future {
		if read.Result() != int32(len(helloData.content)) || string(helloData.check[:len(helloData.content)]) != string(helloData.content) {
			return failWrite(read)
		}
		return fs.CloseAsync(fd).Then(verifyClosed)
	})
}

func verifyClosed(close *AsyncFSOperation) *Future {
	if close.Result() < 0 {
		return failWrite(close)
	}
	return fs.UnlinkAsync(helloPath).Then(fileUnlinked)
}

func fileUnlinked(unlink *AsyncFSOperation) *Future {
	if unlink.Result() < 0 {
		return failUnlink(unlink)
	}
	return fs.StatAsync(helloPath).future.CatchGo(AsyncAppRuntime(), &statContinuation, func(_ int32) (uintptr, int32) {
		_ = std.Puts("long filename write: true\n")
		_ = std.Puts("long filename unlink: true\n")
		return 0, 0
	})
}

// The linker's end of this module's data: where the Go runtime's heap starts.
//
//go:extern __heap_base
var heapBase [0]byte

// Package-level, so the allocation lives on the Go heap.
var heapProbe []byte

// Main is the app entry point the Go runtime shim calls; args carries the
// spawn arguments and is unused here. It prints the banner and returns
// RunAsyncApp's status, which is 0 for a chain that ran to completion — the
// per-step outcomes are reported through the printed lines the boot test
// matches on, not through this value.
func Main(args []string) int32 {
	if len(args) == 1 && args[0] == "listdir" {
		return listDir()
	}
	helloData.content = []byte("go shim long filename\n")
	_ = std.Puts("Hello from Go on WASMOS!\n")
	_ = std.Puts("This is a tiny WASMOS-APP written in Go.\n")
	_ = std.Printf("Entry: main\n")
	// Both values come from the spawn-info buffer. Reported so the startup
	// contract is covered by a behavioural assertion rather than inspection: a
	// guest with no PM endpoint cannot reach any service. std.Printf takes no
	// format verbs, so the line is assembled by hand.
	pm := "false"
	if startup.ProcEndpoint() > 0 {
		pm = "true"
	}
	_ = std.Puts("startup: pm=" + pm + " argc=" + digit(len(args)) + "\n")
	// The TinyGo runtime is initialised before Main: its heap starts at
	// __heap_base, above the module's data and its shadow stack.
	heapProbe = make([]byte, 16)
	heap := "false"
	if uintptr(unsafe.Pointer(&heapProbe[0])) >= uintptr(unsafe.Pointer(&heapBase)) {
		heap = "true"
	}
	_ = std.Puts("runtime: heap=" + heap + "\n")
	for _, arg := range args {
		_ = std.Puts("arg: " + arg + "\n")
	}
	return RunAsyncApp(func() *Future {
		return fs.OpenAsync("/boot/startup.nsh", O_RDONLY).Then(startupOpened)
	})
}
