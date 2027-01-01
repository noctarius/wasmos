# WASMOS Toolchain and SDK

> **Documentation status: Mixed reference and proposal.** Stage 1 is the
> implemented reference: the staged SDK, its sysroot, the language drivers,
> freestanding C++, shared libraries and the packaging step. Stage 2 is a proposal:
> a native `wasm32-unknown-wasmos` LLVM triple. compiler-rt and a C++ standard
> library do not exist.

The WASMOS SDK is the in-tree toolchain repackaged so that a developer outside
this repository can build a WASMOS application without knowing a target triple, a
sysroot, a linker flag, or the container format:

```bash
ninja -C out/<dir> wasmos-sdk
export PATH=$PWD/out/<dir>/wasmos-sdk/bin:$PATH

wasmos-clang hello.c -o hello        # -> hello.wap, runnable by WASMOS
```

---

## Stage 1 versus Stage 2

| | Stage 1 (current) | Stage 2 (not implemented) |
|---|---|---|
| Triple given to clang | `wasm32-unknown-unknown` | `wasm32-unknown-wasmos` |
| Triple the SDK reports | `wasm32-unknown-wasmos` | same |
| WASMOS knowledge lives in | the `wasmos-clang` driver | an LLVM/Clang toolchain class |
| LLVM fork required | no | yes |

Stage 1 deliberately requires no LLVM modification. `wasmos-clang
--print-target-triple` already answers `wasm32-unknown-wasmos`, so build systems
can key off the canonical name before LLVM knows it; the generated code is
identical either way, which is what makes the migration a non-event. The
`TARGET` / `TARGET_LLVM` entries `scripts/sdk/BUILD.py` writes into
`wasmos-sdk.conf` (read by the wrappers as `WASMOS_SDK_TARGET` /
`WASMOS_SDK_TARGET_LLVM`) are where the two names diverge.

---

## The ABI a compiled application must satisfy

`abi/hostcalls.yaml` is the single source of truth for the call surface and
`docs/architecture/13-runtime-and-packaging.md` for the entry and container
contract. What a toolchain must get right:

**Entry point.** There is no `_start` and no WASM start function. The kernel calls
an *export by name*:

| Package kind     | Export             | Supplied by                                        |
|------------------|--------------------|----------------------------------------------------|
| app              | `wasmos_main`      | `crt1.o` (built from `src/libc/src/startup.c`)     |
| driver / service | `initialize`       | the component itself; no crt is linked             |
| async service    | `async_initialize` | `src/libsys/wasm/service_async_entry_wasm.c`       |

The signature is `() -> i32`: the entry takes no parameters. `crt1.o` calls
`main()` and passes its return value to `exit()`, which flushes the buffered
streams and ends the process, so an application never writes either.

**Startup values** are not in registers. They live in a spawn-info transfer
buffer: `wasmos_spawn_info_buffer()` returns a `buffer_id` whose contents are read
with `xfer_buffer_read`. Use the accessors in `wasmos/startup.h`
(`wasmos_startup_args`, `_proc_endpoint`, `_tty`, `_module_count`,
`_module_index`).

**Arguments** arrive as **a list**: each argument followed by a NUL, exactly as the
spawner sent it, so an argument may hold spaces. `wasmos_startup_argv()` turns it
into an argv array and `crt1.o` calls `main(argc, argv)` with the result, so plain C
works:

```c
int main(int argc, char **argv) {           /* argv[1] is the first argument */
    const char *path = argc > 1 ? argv[1] : "/boot/default";
```

Two properties of that argv are worth knowing:

- **`argv[0]` is an empty string, not the program name.** The contract carries only
  what followed the command name, and `wasmos_spawn_info_t` has no name field. The
  slot exists anyway so `argv[1]` is the first argument as the language says;
  filling it means appending a name to the spawn-info header, which is a `TODO` at
  the accessor.
- **An argument the buffer cannot hold whole is dropped, not truncated.** A
  silently shortened path or number is a failure nothing downstream can detect,
  while one fewer argument is visible in `argc`.

A command line a person types is split into that list once, by the shell
(`wasmos/args.h`: spaces separate arguments, `"..."` and `'...'` quote, `\`
escapes), so `play "/user/My Music/a.ogg"` reaches `play` as one argument.
`wasmos_startup_args()` gives the arguments joined by spaces, for `key=value`
scanners; it cannot tell a space inside an argument from one between two.

The Rust, Go and AssemblyScript entry shims pass the arguments too,
with the first argument at index 0 rather than at index 1 as in C. The Zig shim
splits the list before calling `main` and exposes them through `cliArgs()`
(`src/libc/zig/wasmos.zig`), but `main` itself takes no parameters. Passing them
to `main` and aligning the indices is tracked in #208.

**Imports** are declared, never inferred. Every host call is an import of module
`wasmos` declared through `WASMOS_WASM_IMPORT` in `wasmos/api.h`, generated from
the IDL. The linker runs *without* `--allow-undefined`, so a symbol that is
neither defined nor a declared import is a link error. The exception is a module
that loads or is a shared library: it links with
`--unresolved-symbols=import-dynamic`, and the loader resolves or refuses the
symbol (*Shared system libraries* below).

**Exports** of a statically linked C module are exactly `memory` and the entry
symbol; `--strip-all` removes the rest. The Rust and Go drivers and modules that
use shared libraries export more, described with each below.

**Predefined macro.** `__wasmos__` is defined to 1. `__unix__`, `__linux__` and the
POSIX feature macros are not: WASMOS satisfies none of those contracts.

---

## SDK layout

```text
out/<dir>/wasmos-sdk/
├── bin/            wasmos-clang, wasmos-clang++, wasmos-zig, wasmos-asc,
│                   wasmos-rustc, wasmos-tinygo, wasmos-ld, wasmos-ar,
│                   wasmos-nm, wasmos-ranlib, wasmos-strip, wasmos-objdump,
│                   wasmos-pack, wasmos-inspect
├── libexec/wasmos/ make_wasmos_app, wasm_inspect.py, wasm_stack_check.py,
│                   sdk_needed.py, as_coroutine_transform.mjs
├── sysroot/
│   ├── include/    libc headers, sys/, and wasmos/ (libc + libsys + libui
│   │               + libcbor + libvg), with the generated ABI headers under
│   │               wasmos/abi/; the driver headers; and the monocypher,
│   │               TinyCBOR, nanosvg and TinyVG headers; with
│   │               WASMOS_LIB_ZLIB, wasmos/libz.h and zlib.h, zconf.h;
│   │               with WASMOS_LIB_ZSTD, wasmos/libzstd.h and zstd.h,
│   │               zstd_errors.h (no zdict.h: no dictionary builder);
│   │               with WASMOS_LIB_BZIP2, wasmos/libbz2.h and bzlib.h;
│   │               with WASMOS_LIB_LZMA, wasmos/liblzma.h, lzma.h and
│   │               lzma/*.h; with WASMOS_LIB_COMPRESS,
│   │               wasmos/libcompress.h
│   └── lib/wasm32-unknown-wasmos/  crt1.o, libc.a, libui.a,
│                   libcbor.a, libvg.a, libtinycbor.a, libnanosvg.a,
│                   libtinyvg.a, libmonocypher.a; libc.wlp,
│                   libui.wlp, libcbor.wlp, libvg.wlp; libz.a and
│                   libz.wlp with WASMOS_LIB_ZLIB; libzstd.a and
│                   libzstd.wlp with WASMOS_LIB_ZSTD; libbz2.a and
│                   libbz2.wlp with WASMOS_LIB_BZIP2; liblzma.a and
│                   liblzma.wlp with WASMOS_LIB_LZMA; libcompress.a and
│                   libcompress.wlp with WASMOS_LIB_COMPRESS; and pic/
│                   (position-independent crt1.o, libm.a, libtinycbor.a,
│                   libnanosvg.a, libtinyvg.a, libmonocypher.a)
├── share/
│   ├── cmake/WASMOS/  WASMOSToolchain.cmake, Platform/WASMOS.cmake
│   └── wasmos/        default-manifest.toml, zig/*.zig + zig/compat/*.h,
│                       assemblyscript/*.ts + assemblyscript/library/*.ts,
│                       rust/*.rs + rust/libraries/*.rs, go/*.go +
│                       go/library/*.go + go/c/*.c
└── wasmos-sdk.conf  resolved tool paths and version, sourced by the wrappers
```

The sysroot is relocatable: each wrapper resolves `bin/../sysroot` from its own
real path, so the SDK can be moved or extracted anywhere — verified on Linux by
moving a staged tree and by invoking a driver through a symlink on `PATH`, which is
where a `readlink -f` would have been a macOS-only assumption.

Stage 1 borrows the host LLVM rather than shipping one, so `wasmos-sdk.conf` records
absolute tool paths. A staged SDK therefore relocates freely **on the machine that
staged it** and not to another machine; each driver checks its compiler up front and
says so, naming that file, rather than dying on a raw "not found".

Portability of the drivers themselves is checked where it is harshest: all eight
parse and run their argument handling, manifest reading and path resolution under
**busybox `ash` and busybox `awk`** on Linux, which is a stricter environment than
either macOS `sh` or CI's Ubuntu `dash`. What that does *not* cover is the
compilers: a full Linux build of the five languages happens in CI's `defconfig`
job, which installs zig, the Rust wasm target, TinyGo and AssemblyScript and builds
`run-qemu-test` — and every SDK smoke app is staged on the ESP that target boots, so a
driver that breaks on Linux fails that job rather than going unnoticed.

### Why the sysroot rewrites headers on install

Several public headers include the generated ABI headers by a repo-relative path
(`../../../../abi/generated/c/…`), at three different depths. That is deliberate
in-tree: the generated files live outside `src/` to stay out of format and lint
scope, so no `-Iabi/generated/c` has to be threaded through every compile that
pulls in libc. No sysroot can reproduce those depths, so
`scripts/sdk_stage.py` installs the generated headers under
`sysroot/include/wasmos/abi/` and rewrites **every** staged header, then asserts
that none still carries one.

Rewriting only `api.h` — which is what this did first — left `wasmos_driver_abi.h`
broken, and with it `wasmos/{ipc,proc,net}.h` and `wasmos/libsys.h`: every header an
app doing IPC needs. The SDK could build hello-world and could not build anything
that talks to a service. `tests/test_sdk_headers.py` compiles every public header on
its own so that class of hole is caught by a test rather than by a developer.

---

## Compiler usage

```bash
wasmos-clang hello.c -o hello              # module + .wap
wasmos-clang -O2 hello.c -o hello
wasmos-clang --emit-wasm hello.c -o hello.wasm     # stop at the module
wasmos-clang --wasmos-manifest=app.toml app.c -o app
wasmos-clang++ app.cpp -o app              # -fno-exceptions -fno-rtti
```

A `-c` invocation compiles only: no crt, no libraries, no packaging. That is the
shape a build system drives, compiling each source before linking the objects, and
it is what makes the CMake integration below work. With `WASMOS_CC_LAUNCHER` set
to the path of a compiler launcher (`WASMOS_CC_LAUNCHER=ccache`), a `-c`
invocation runs its compiler through it; linking and packaging never do.

Configuration queries use the standard clang spellings where they exist:

```bash
wasmos-clang --version              # SDK version, then the underlying clang
wasmos-clang --print-sysroot
wasmos-clang --print-target-triple
wasmos-clang --print-manifest       # the manifest this invocation would use
```

### C guest traps

- **The shadow stack defaults to 4 KiB** (`[link] stack_size`). A local array of
  4 KiB or more overflows it; the stack wraps below zero to an address near 4 GiB
  and WARP reports "Could not extend linear memory", because
  `Runtime::handleExtensionRequest` refuses any request past `UINT32_MAX`. The
  message names the symptom, not the cause: a large buffer in a small module
  belongs in a `static`, or `stack_size` is raised in the manifest.
- **`__builtin_wasm_memory_grow` returns `size_t`**, which is unsigned on wasm32,
  so a `< 0` test never fires. A failed grow returns `(size_t)-1`; compare
  against that (`src/libc/src/stdlib.c`, `HEAP_MEMORY_GROW`).
- **A module with a library in its link set calls `memcpy` through the
  library.** A `memcpy` in a per-pixel or per-word inner loop is a
  cross-module call each time, which dominates a pixel loop; assemble the word
  by hand, or copy whole rows.

An output name without `.wasm` produces a `.wap`; `--emit-wasm` or an explicit
`.wasm` output stops at the module. The `.wasm` is never hidden — the WebAssembly
pipeline stays independently testable.

## Zig

```bash
wasmos-zig app.zig -o app            # -> app.wap
wasmos-zig --emit-wasm app.zig -o app.wasm
```

The tree is written against Zig 0.17.x, the release CI pins; `configure` refuses
any other, because Zig changes its language and standard library between minor
releases and a mismatch otherwise fails deep inside the build. `./configure
--zig <path>` selects a specific installation.

The Zig driver hides more than the C one, and two of the things it hides are not
conveniences:

- **The 8 KiB shadow stack is forced.** Zig's default is 1 MB, placed first, so a
  module's globals land above 1 MB and it must declare at least 2 MiB of linear
  memory; with a small stack the same module fits a single 64 KiB page like a C
  one. The driver always passes `--stack` and then runs `wasm_stack_check`, which
  is how a stack that failed to take effect gets caught — see *The layout check is
  a size guard* below for what that check does and does not mean.
- **The runtime shims are staged, not passed.** Zig resolves
  `@import("wasmos.zig")` beside the importing file, so the driver copies the app
  and `share/wasmos/zig/{wasmos,coroutine,wasmos_io,wasmos_status}.zig` and every
  `lib*.zig` binding there
  into one directory and
  compiles there. That is why the shims live under `share/` rather than in the sysroot:
  they are source compiled with the app, not headers or archives.

An `-l<name>` archive (`-lc` for libm and `qsort`) is linked after the app's C
files: with an archive the driver compiles those files to objects first
(`zig build-obj`) and passes them ahead of it, as `zig build-exe` would
otherwise hand `wasm-ld` the archive first, and a member that defines what a C
file also defines (the service runtime in `libc.a`, which a Zig app compiles
from `src/libsys/wasm` with its compat headers) would collide with it.

A Zig guest's `main` returns `u8`, not `void` — the shim's `wasmos_main` export
casts it to the process exit status.

`std.log`, `std.debug.print` and panic messages need an OS layer, which std does
not have on `*-freestanding`. `wasmos_io.zig` is WASMOS's `std.Io`, and std reads
it only from declarations in the ROOT source file:

```zig
const wasmos_io = @import("wasmos_io.zig");
pub const std_options = wasmos_io.guest.std_options;
pub const std_options_debug_io = wasmos_io.guest.io;
pub const panic = wasmos_io.guest.panic;
```

Without them, `std.log` has nowhere to write and a panic traps without a message.
`std.log.scoped(.name).info(...)` prints `[name] text` as one console write, so
a line of up to 255 bytes, newline included (one console record), is never cut
by another process's output. Longer lines are truncated to that. The other
levels add `warning:`, `error:` or `debug:`. The console is the only file and is
not a terminal; an operation that opens, looks up or spawns anything returns
that operation's `std.Io.failing` error. Guests build ReleaseSmall, where std's
safety checks are compiled out, so the panic handler sees `@panic` and
`std.debug.panic`, not overflow or bounds failures.

Additional `.zig` files passed on the command line are staged alongside. Extra C
sources (the coroutine and libui shims that `examples/zig/calculator` links) are
passed the same way: the driver hands them to `zig build-exe` behind a `-cflags`
block whose include path is `share/wasmos/zig/compat` and then the sysroot.

## AssemblyScript

```bash
wasmos-asc app.ts -o app             # -> app.wap
wasmos-asc --emit-wasm app.ts -o app.wasm
```

What this driver hides follows from how `asc` resolves imports: it has no include
path and resolves every import relative to the entry file. So the whole AS runtime
is staged **flat** beside a copy of the app, and the entry is the runtime's own
`runtime.ts`, which imports `"./app"` — the developer's file is staged under that
name whatever it is called. The flat `"./name"` import convention across the AS
sources is a consequence of this, not a style choice.

Three fixed choices come with it. `--transform as_coroutine_transform.mjs` lowers
`@coroutine` functions into their state machines and is inert for a module that
uses none, so it applies unconditionally rather than being an opt-in to remember.
`--runtime minimal` is the WASMOS choice: AS's TLSF allocator, with a collector
that runs only on `__collect`, which nothing calls, so an object stays
allocated for the life of the process. TLSF adds each growth of the memory as a
region of its own, so pages the kernel commits for a transfer-buffer mapping
are never part of the heap. A runtime given to `asc` by path is compiled as the
incremental GC's, with a shadow stack and write barriers, which is why the
runtime is not forked. `--enable threads` lets the libc's completion-channel
client (`chan.ts`) read and write its rings with atomic loads and stores
([33-completion-ports.md](architecture/33-completion-ports.md), "Memory
Ordering"); the memory stays unshared, and an AS module is linked without a
maximum, so the channel allowance other languages add to `max_memory` does not
apply.

`asc` resolves `abort` to the `abort(void)` that `libc.wlp` exports, which has
a different signature; `wasmos-asc` binds it to a trapping handler with `--use
abort=dylink/wasmosAbort` (`scripts/sdk/wasmos-asc`). `asc` runs inside the stage
directory, so a `--use` path is the staged file name, not the source path.

An AS guest's `main` takes the args array — `export function main(args:
Array<string>): i32` — and omitting the parameter does not compile.

`[link] initial_memory` is in bytes like every other language; `asc` takes pages,
and a value that is not a whole number of 64 KiB pages is refused rather than
rounded.

## Rust

```bash
wasmos-rustc app.rs -o app           # -> app.wap
```

An app declares the binding as a sibling module:

```rust
#![no_std]
#![no_main]
mod wasmos;
```

and the driver stages it so that resolves — `wasmos.rs` beside a copy of the app,
and its own `pub mod coroutine;` child under `wasmos/`, because a plain `mod`
declaration nests where an `#[path]` escape does not. (In tree an app reaches the
binding with `#[path = "../../../src/libc/rust/wasmos.rs"]`, which an out-of-tree
app cannot write.)

**The shadow stack is overridden**, for the same reason as Zig: rustc defaults to
1 MB with `--stack-first`, so the app's data lands above 1 MB and the module must
declare at least 2 MiB. Without the override a one-page manifest cannot link at all
— 1 MB of stack does not fit in 64 KiB of declared memory. With it, an SDK-built
Rust module has the same low layout as a C one and fits the default manifest.

The C entry points the binding declares as `extern "C"` (coroutines, the event
loop, async filesystem) come from `libc.a` in the sysroot, which carries the
service runtime, linked through `-C link-arg=-L… -C link-arg=-lc`; archive
semantics pull in only what the app references.

Extra `.rs` files on the command line are staged beside the app. Extra `.c`
files are compiled with the SDK's clang and linked into the module; a
`-D<name>[=<value>]` given to the driver is a define for them, as it is for
`wasmos-zig`'s C sources. Each reaches the C compiler as one argument, so a
value may contain spaces (`'-DGREETING="hello world"'`).

A Rust module exports more than a C one — `__heap_base`, `__data_end` and the
app's own `main` alongside `wasmos_main` — because rustc adds those to the link
line. They are inert: the kernel resolves the entry by name.

## Go (TinyGo)

```bash
wasmos-tinygo app.go -o app          # -> app.wap
```

The entry is `func Main(args []string) int32` in `package main` — capital M.

This is the most involved driver, because TinyGo is configured by a **target file**
rather than by flags, and that file cannot be shipped ready-made:

- Its `extra-files` — the C shims a Go guest links (coroutine runtime, IPC-future
  bridge, Go coroutine trampoline, service runtime, async app entry) — are resolved
  **relative to `TINYGOROOT`**, i.e. wherever TinyGo is installed on this machine.
  So the driver generates the target per invocation, after asking
  `tinygo env TINYGOROOT`, with those paths computed against it. The shims are
  copies inside the SDK (`share/wasmos/go/c/`) rather than references into a source
  tree, because the SDK is what moves with the developer.
- Its `cflags` carry the include paths those C files need, which point at the
  sysroot.

TinyGo also builds a **package**, not a file, and in GOPATH mode a bare directory
name is read as an import path — so the app and the Go runtime files (`share/wasmos/go/*.go`) are staged
into one directory and built as `./dir` from its parent.

`wasm-opt` must be resolvable: TinyGo drives Binaryen itself. The driver passes it
explicitly rather than relying on the child process's `PATH`.

A bodyless Go function bound to a C function is declared with `//export`,
never `//go:linkname`: TinyGo gives a `linkname` declaration an extra context
parameter that no C definition has, so the signatures disagree at link
(`src/libc/go/coroutine.go`).

A Go module exports more than a C one (`fminimum`, `fmaximumf`, …, from TinyGo's
math runtime). They are inert.

## The layout check is a size guard, not a safety property

`scripts/wasm_stack_check.py` runs after every Zig and Rust build and fails on a
module whose stack pointer is not the driver's stack size (8 KiB) or whose data ends
above a 32 KiB budget, to which a fixed-layout main module's `library_region` is
added. What it actually
verifies is that the small shadow stack took effect: a module that reverted to its
toolchain's 1 MB default trips it, and such a module must declare 2 MiB of linear
memory instead of one page.

It was documented for a long time as something stronger — that a fixed 16-page
(64 KiB) `MEM_REGION_WASM_LINEAR` mirror bounds every pointer a host call receives,
so globals above it fail *silently*. That is no longer true, and the correction
matters because it is the kind of claim that gets built on: reserved-VA linmem
made `mm_context_rebind_wasm_linear` and `mm_context_bind_wasm_linear_scattered`
(`src/kernel/memory.c`) **repoint and resize** that region to the guest's real
linear memory, so the pages allocated at context creation are a bootstrap default
rather than the bound a running guest is checked against.

Measured on 2026-08-21 rather than argued: a Zig module built with
`--stack 1048576` — data at `0x100000`, failing the check outright — executed
`console_write` *and* read its spawn-info buffer through `xfer_buffer_read`, with
pointers above 1 MB, under **both** runtimes. `examples/rust/hello` has had data at
`0x100000` all along and passes its guest test on both. #387 carries the
open question of whether the budget should be relaxed.

## Linker behavior

The driver passes, and a developer does not:

| Concern | Default |
|---|---|
| Entry | `--no-entry` plus `--export=<manifest entry>` |
| Undefined symbols | an error; `--allow-undefined` is **not** passed (shared-library links: `--unresolved-symbols=import-dynamic`) |
| Stack | `-z stack-size=` from the manifest's `[link]` |
| Initial / max memory | from `[link]`; the maximum is the declared `max_memory` plus the channel allowance (below) |
| Symbols | `--strip-all` |
| Runtime libraries | `crt1.o`, `-lc` (libc and the service runtime) |

## C++

`wasmos-clang++` works for freestanding C++: classes, templates, and anything that
needs no runtime support. It passes `-fno-exceptions -fno-rtti
-fno-threadsafe-statics -fno-use-cxa-atexit`, and there is no wasm32 `libc++`, so
the standard library is not available — `<vector>` and `<string>` are a later
milestone.

One difference from the C path is load-bearing and worth knowing before it bites:
**the C++ compile does not pass `-ffreestanding`.** Under `-ffreestanding` the
standard gives `main` no special status, so clang mangles it to `_Z4mainv` and
`crt1.o`'s `extern int main(int, char **)` goes unresolved — the failure surfaces
as `undefined symbol: main` from a program that plainly defines one. Dropping the
flag restores `main` as the program entry and costs nothing else: `-nostdlib`
still links no host library, the sysroot headers still satisfy every include,
`-fno-builtin` still blocks libc-shaped lowering, and the `__main_void` /
`__original_main` adapters clang then emits are unreferenced and collected by the
linker. A native `wasm32-unknown-wasmos` target would state the entry contract
directly, which is the Stage 2 fix; until then this asymmetry is deliberate and
lives in one place, `scripts/sdk/wasmos-clang`.

## Runtime libraries

| Library | Contents |
|---|---|
| `crt1.o` | the `wasmos_main` export and the bridge to `main()` |
| `libc.a` | `string`, `stdio` (with `scanf` and buffered `FILE` streams), `stdlib` (with `process`: `exit`, `abort`, `getenv`, `system`), `ctype`, `math` (openlibm), `time` (calendar conversions, UTC as local time, no clock), `unistd`, `args`, `dlfcn`, `spawn_info`, `ipc_managed`, `script`; and the service runtime of `src/libsys/wasm`: coroutines, IPC futures, the service runtime, service-class watches, the sysfs owner helper |
| `libui.a` | the widget toolkit (`wasmos/libui.h`); not linked by default, an app that includes `libui.h` adds `-lui` |
| `libcbor.a`, `libvg.a` | CBOR (`wasmos/libcbor.h`, on TinyCBOR, with the package and app-manifest reader of `wasmos/wap_meta.h`) and vector images (`wasmos/libvg.h`, on nanosvg and TinyVG); not linked by default |
| `libz.a` | deflate, zlib and gzip (`wasmos/libz.h`, and zlib's own `zlib.h` API, over zlib-ng in zlib-compat mode); not linked by default, an app adds `-lz`. Staged only when the tree builds it (`WASMOS_LIB_ZLIB`), as are its headers and its Zig, Rust, Go and AssemblyScript bindings |
| `libzstd.a` | Zstandard (`wasmos/libzstd.h`, and zstd's own `zstd.h` API); not linked by default, an app adds `-lzstd`. Staged only when the tree builds it (`WASMOS_LIB_ZSTD`), as are its headers and bindings |
| `libbz2.a` | bzip2 (`wasmos/libbz2.h`, and libbzip2's own `bzlib.h` API, without its BZFILE functions, #1174); not linked by default, an app adds `-lbz2`. Staged only when the tree builds it (`WASMOS_LIB_BZIP2`), as are its headers and bindings |
| `liblzma.a` | LZMA/XZ (`wasmos/liblzma.h`, and liblzma's own `lzma.h` API, without the multi-threaded coders); not linked by default, an app adds `-llzma`. Staged only when the tree builds it (`WASMOS_LIB_LZMA`), as are its headers and bindings |
| `libcompress.a` | one API over every compression method the tree carries, format detection and zip archives (`wasmos/libcompress.h`, over minizip-ng); not linked by default, an app adds `-lcompress` and the codec archives after it (`-lz`, and `-lzstd`, `-lbz2`, `-llzma` as the tree builds them). Staged only when the tree builds it (`WASMOS_LIB_COMPRESS`), as are its header and bindings |
| `libtinycbor.a`, `libnanosvg.a`, `libtinyvg.a` | the third-party cores on their own, for a module that calls them directly; not linked by default |
| `libmonocypher.a` | [Monocypher](../libs/monocypher) 4.0.3: Ed25519, X25519, BLAKE2b, ChaCha20-Poly1305, Argon2, SHA-512; not linked by default, an app adds `-lmonocypher` (`examples/c/crypto_smoke`). C and C++ only: the Rust, Zig and TinyGo drivers do not pass library arguments to the link, and AssemblyScript has no link step |

### Shared system libraries (`-pie`)

`libc.wlp`, `libui.wlp`, `libcbor.wlp`, `libvg.wlp`, `libz.wlp`, `libzstd.wlp`, `libbz2.wlp`, `liblzma.wlp` and `libcompress.wlp` are the same libraries built as
`dylink.0` library packages ([Dynamic Libraries](architecture/41-dynamic-libraries.md));
they are staged on the ESP under `system/lib`. Linking statically stays the
default. `libvector.wlp` (`wasmos/libvector.h`, `-lvector`), built from Rust,
exists only as a library package. A C or C++ program opts into the shared libraries by compiling with
`-fPIC` and linking with `-pie`:

```bash
wasmos-clang -fPIC -c app.c
wasmos-clang -pie app.o -lui -o app        # -> app.wap, NEEDED libui.wlp,
                                           #    libc.wlp
```

A `-pie` module imports the link set's memory and table and records
`libc.wlp`, which needs no other library, in its NEEDED list in place of
`libc.a`; `-l<name>` names `lib<name>.wlp` when the sysroot has one (`-lui`)
and otherwise an archive in `lib/pic`. The math functions come from `pic/libm.a`.
The whole link set lives in the main module's memory, bounded by its
`[link] max_memory`: the driver refuses a `max_memory` smaller than the main
module's shadow stack (`[resources] stack_pages`), a 64 KiB shadow stack per
library and the initial memory, and a `-pie` module without a manifest of its
own may grow to 16 MiB. `wasmos-clang -fPIC -shared` builds a library package
(`.wlp`) of one's own. A link set runs each member from its
package's AOT binary when the manifest sets `aot = true`.

`wasmos-clang` without `-pie` builds a fixed-layout main module that loads
the libraries when the manifest sets `[link] library_region` (doc 41,
"Consumers in Other Languages"): its data starts `library_region` bytes above
1024, and it links no archive whose library `[libraries] needed` names
(`libc.a` for `libc.wlp`, an `-l<name>` for
`lib<name>.wlp`). Without `libc.a` it links the position-independent `libm.a`
and exports `__heap_base`, the heap `libc.wlp`'s allocator manages; a
reference to library data is a link error, and `stdin`, `stdout` and `stderr`
are function calls (`stdio.h`), so they are not library data.
`-pie` together with `library_region` is refused.

`wasmos-zig` and `wasmos-rustc` build the same kind of module: the region
follows the module's 8 KiB shadow stack, its data starts `library_region` bytes above the stack, functions it
does not define are imported from the libraries named in `[libraries] needed`,
and the archive a named library replaces is not linked (`libc.a` for Rust; for Zig,
an `-l<name>` whose `lib<name>.wlp` is named). Such a module calls a library's
functions but cannot address a library's data.

`wasmos-tinygo` does the same with a 64 KiB shadow stack, and leaves the
service runtime shims out when `libc.wlp` is named; the Go binding declares C
functions with `//export`, which gives them the C signature a library export
has. `wasmos-asc` starts the data at `1024 + library_region` (an AssemblyScript
module has no shadow stack) and binds asc's `abort` to a trapping handler in
the module. Both export the language runtime's allocator, which `libc.wlp`'s
`malloc` family forwards to (doc 41, "Consumers in Other Languages"). A `-pie` link
resolves `-ltinycbor`, `-lnanosvg`, `-ltinyvg` and `-lmonocypher` to their
position-independent archives in `lib/pic`.

A link set holds one C library and one service runtime. The drivers count
`libc.wlp` as named when a system library the manifest names needs it
(`libcbor.wlp`, `libvg.wlp`, `libui.wlp`; `libexec/wasmos/sdk_needed.py`), and
then link no `libc.a`. A module whose link set loads `libc.wlp` must not
compile the runtime sources of `src/libsys/wasm`, `src/shared/coroutines` and
`src/shared/libsys` (`coroutines_wasm.c`, `coroutines_core.c`,
`ipc_future_wasm.c`, `service_runtime_wasm.c`, `svc_watch.c`,
`sysfs_owner.c`) itself: `libc.wlp` calls its own copy, and a second one
keeps state `libc.wlp` never sees. `wasmos-clang`, `wasmos-zig` and
`wasmos-rustc` refuse such a source when it is handed to them. The drivers
match the source by its place in the tree (`*/shared/coroutines/coroutines_wasm.c`,
`*/libsys/wasm/ipc_future_wasm.c`, ...), not by basename: a module's own file
that merely shares a basename with a runtime source is its own and links.

### Migrating from libsys.a and libsys.wlp

The wasm service runtime is part of libc (#810); `libsys.a` and `libsys.wlp`
are no longer shipped. For an out-of-tree project:

- `[libraries] needed`: drop `libsys.wlp`; `libc.wlp` carries the runtime.
- Link lines: drop `-lsys`; `-lc`, which every driver links, carries the
  runtime.
- The package reader (`wasmos/wap_meta.h`: `wasmos_wap_*`, `wasmos_cbor_*`) is
  in `libcbor.a` and `libcbor.wlp`: link `-lcbor` instead of `-ltinycbor`, or
  name `libcbor.wlp`.

### Headers and compiler-rt

`stdint.h`, `stddef.h`, `stdbool.h` and `stdarg.h` come from clang's freestanding
resource headers and are not shipped in the sysroot.

There is no `errno.h`, and there will not be one: WASMOS reports failure through
the packed `(domain, code)` values single-sourced in `abi/errors.yaml` (see
`skills/wasmos-add-error`), and a parallel POSIX `errno` channel would reintroduce
exactly the ambiguity that model removes. `wasmos/abi/wasmos_status.h` is the
header that answers "what went wrong".

Every C guest is compiled with `-mno-nontrapping-fptoint`, so a float-to-int
conversion is the trapping `i32/i64.trunc` form rather than the saturating
`0xFC 0x00..0x07` one clang's default wasm CPU emits. WARP executes both
forms (WARP's saturating forms are a sanctioned patch, AGENTS.md); the trapping
one is chosen because C leaves an out-of-range conversion undefined, and a trap
surfaces that bug where saturation would hide it. The flag is set in both
`scripts/sdk/wasmos-clang` and the wasm32 profile of
`scripts/buildgen/toolchains.py`. Zig, Rust and TinyGo guests keep their
toolchains' default, the saturating forms.

There is also no `libclang_rt.builtins-wasm32.a`, and the gap is narrower than a
freestanding target usually implies. WebAssembly has native i64 divide, remainder
and multiply and native float conversions, so **64-bit C arithmetic needs no
compiler-rt at all**. The only shape that does is `__int128`, which reaches exactly
eight symbols:

```
__multi3  __udivti3  __divti3  __umodti3  __modti3     (integer)
__fixdfti  __fixunsdfti  __floatuntidf                 (double <-> i128)
```

Nothing in the tree uses `__int128`, and because the C link does not pass
`--allow-undefined`, a guest that reaches one gets a link error naming the symbol
rather than a module that loads and traps. `tests/test_sdk_arithmetic.py` pins both
halves of that boundary — 64-bit code links, `__int128` fails by name — so building
compiler-rt later is a change that test will notice.

---

A package that declares a privileged capability (anything beyond `ipc.basic`)
is granted it only if it is signed with the key of the build that made the
running kernel ([Capability and Policy](architecture/10-capability-and-policy.md),
"Signed Packages"). `wasmos-pack ... --sign <seed.hex>` signs with a seed file;
for a package to run privileged on a given system it has to be signed with that
system's seed (`WASMOS_SIGNING_KEY`, or the build directory's
`signing/dev-seed.hex`). An unprivileged app needs no signature.

## Manifest

The manifest is the `.wap` container's input and the driver's configuration. The
grammar is the TOML subset `scripts/make_wasmos_app.c` accepts. The link-time sizes
in `[link]` are read by the SDK drivers and ignored by the packer:

```toml
version = 1

[package]
name = "hello"
entry = "wasmos_main"
kind = "app"            # "app" | "driver" | "service" | "library"
native = false

[resources]              # kernel runtime hints, in 4 KiB pages
stack_pages = 16
heap_pages = 16

[link]                   # link-time sizes in bytes, read by the drivers
stack_size = 4096
initial_memory = 65536
max_memory = 65536
# library_region = 393216  # room for shared libraries in a fixed-layout main module

# [libraries]            # shared libraries a fixed-layout main module loads
# needed = ["libc.wlp"]

[deps]                   # optional: peers by service name or "class:<name>"
wants = ["fs.vfs"]       # also needs / provides; data only, never gates start

[[capabilities]]
name = "ipc.basic"
flags = 0
```

`[resources]` and `[link]` are different things with confusingly similar names:
`[resources]` sizes the *kernel's* runtime allocations for the process, `[link]`
sizes the *module's* own linear memory and shadow stack.

`[link]` is where an app's memory lives for the in-tree build too, not only for the
SDK: `guest()` (`scripts/buildgen/wasmos_rules.py`) passes the module's
`linker.metadata` to the driver as `--wasmos-manifest=` and makes it a build input,
and takes no stack or memory parameters of its own. Omit a key to take the default; writing a
default out explicitly is noise a test rejects, so a value present in a manifest is
one somebody chose. `tests/test_link_memory_manifest.py` checks that what a
manifest asks for is what the module declares — the failure it exists for is a
module that links fine and is sized wrong, which does not surface at the link step
but later, inside a host call whose window did not fit.

C, Zig, AssemblyScript and Rust take their memory sizes from `[link]`, so an app is
sized in one file in any of them. `wasmos-tinygo` reads only `library_region`; TinyGo
sizes the module's memory itself. The section is in **bytes** in every
language; `asc` wants pages, and the conversion happens in one place
(`scripts/sdk/wasmos-asc`), where a value that is not a whole number of 64 KiB
pages is an error rather than a silent round. Each driver keeps its own defaults for
keys a manifest omits — the C one pins a maximum, the Zig and AssemblyScript ones
leave the module without any — so only declared keys are checked.

**The channel allowance.** A module's maximum is its `max_memory` plus a fixed
channel allowance, `WASMOS_SDK_CHAN_MEMORY_ALLOWANCE` (192 KiB,
`scripts/sdk/BUILD.py`, recorded in `wasmos-sdk.conf`): linear memory for the
completion-channel rings libsys maps for the module's file calls, two fs channels
at libc's sizes (docs/architecture/33-completion-ports.md, "Mapping cost"). The
declared `max_memory` states the module's own need, and every driver that links a
maximum adds the allowance on top of it: `wasmos-clang` and `wasmos-rustc` always
(their default maximum included), `wasmos-zig` when the manifest declares one. A
module linked without a maximum (AssemblyScript, a Zig module that declares none,
TinyGo) has no ceiling to raise. The in-tree build and an SDK build get the same
maximum, because `guest()` links through these drivers;
`tests/test_link_memory_manifest.py` expects the declared `max_memory` plus the
allowance.

With no `--wasmos-manifest=`, the driver falls back to
`share/wasmos/default-manifest.toml` and substitutes the output basename for the
package name, leaving the substituted copy beside the output as
`<name>.manifest.toml` — so what was packed is inspectable rather than implied. Those defaults describe a one-page application and are only right
for trivial programs: a transfer buffer, a framebuffer, or a socket ring mapped into
the module is placed above its current memory size and raises that size, so
`max_memory` has to leave room for every window the application maps. Every non-trivial app therefore ships its
own manifest.

Names destined for the ESP must survive FAT 8.3, which is why the SDK's own smoke
app is staged as `sdkhello.wap`.

---

## One toolchain, not two

**The in-tree build compiles through the SDK drivers — in every language.** No
WASM target in this repository invokes a compiler directly: every guest module goes
through `guest()` in `scripts/buildgen/wasmos_rules.py`, which calls `wasmos-clang`,
`wasmos-zig`, `wasmos-asc`, `wasmos-rustc` or `wasmos-tinygo` from the staged SDK.
`guest()` supplies only what is genuinely its own — the sources, the output path and
the manifest — and the driver owns the triple, the sysroot, the flags, the staging, the
crt or runtime shims and the link line.

That is what makes the SDK the toolchain rather than a parallel copy of it. Before,
each helper spelled out its own flag set and each driver spelled out another: five
pairs of them, and in every pair the copy the tree exercised was the helper's.
Sharing the archives (below) removed the duplicated *libc*; this removes the
duplicated *flags*, per language:

| Was duplicated | Now owned by |
|---|---|
| the wasm linker flags, sysroot, `crt1.o` | `wasmos-clang` |
| `--stack 8192`, the layout check, shim staging, the C-compat include order | `wasmos-zig` |
| the coroutine transform, the runtime choice (`--runtime minimal`), the threads feature, flat staging, the entry convention | `wasmos-asc` |
| the `-C link-arg` set and the libsys shims | `wasmos-rustc` |
| the TinyGo target file and its `TINYGOROOT`-relative `extra-files` | `wasmos-tinygo` |

Two whole mechanisms went with them: `src/libc/go/wasmos-tinygo.json.in`, the target
template the in-tree Go build filled in (the driver generates it per invocation, and
the two were verified field-for-field identical before the template was deleted),
and the three shim-object rules the Rust build compiled by hand (the driver links
`libsys.a`, which already contains them; since #810 that is `libc.a`).

The switch was verified by comparing artifacts against a tree built before it:
**all six AssemblyScript modules and all five Zig modules came out byte-for-byte
identical**, including the four AS drivers that use the `initialize` convention and
the Zig calculator with its C shims. The Go module moved by 4 bytes and the two Rust
modules by ~20, the latter because they now take the driver's small shadow stack —
`examples/rust/hello` had its data at 1 MB and now has it at `0x2000`, which is the
same layout an SDK-built module gets.

Parameters disappeared from every call site as a result, because the manifest
already carried each of them and a second spelling could only drift:

| Was | Now | Helper |
|---|---|---|
| `EXPORT wasmos_main` | `[package] entry` | C |
| `STARTUP_SHIM` | implied: `crt1.o` is linked exactly when the entry is `wasmos_main` | C |
| `NO_BUILTIN` | unconditional — libc owns the `mem*` family | C |
| `LIBC_SRC`, `INCLUDE_DIRS` | the driver stages its own shims and compiles C against the sysroot | Zig |
| `ENTRY_NAME` | the entry convention follows from `[package] entry` | AssemblyScript |
| `INITIAL_MEMORY_PAGES` | `[link] initial_memory`, in bytes | AssemblyScript |

`guest()` accepts none of them. The same rule decides
three different things from one field: an entry of `wasmos_main` means C links
`crt1.o` and AssemblyScript stages the app behind `runtime.ts`; an entry of
`initialize` means neither. All three were
verified redundant before removal: across 38 targets, `EXPORT` matched the
manifest's `entry` every time and `STARTUP_SHIM` was present exactly when that entry
was `wasmos_main`. Routing every target through the driver left 60 of 62 modules
byte-for-byte the same size, the two exceptions being modules no C helper builds.

Two consequences worth knowing:

- **`llvm-ar` is required to build anything.** It builds the archives every WASM
  target links against. It ships with the same LLVM install that provides the
  clang, lld and `llvm-objcopy` this build already needs.
- **A symbol defined by both an application and libc is no longer a duplicate
  symbol error.** Archive members are pulled only to resolve something undefined,
  so the application's definition silently wins. That was a link failure when libc
  was compiled into every module.

Only *entry* shims are still compiled per target: an entry symbol has to be
present whether or not anything references it, which is exactly what an archive
will not guarantee. `crt1.o` is named on the link line for the same reason.

## Building the SDK

```bash
./configure out/<dir> configs/<name>_defconfig
ninja -C out/<dir> wasmos-sdk
```

The `wasmos-sdk` target produces the tree under `out/<dir>/wasmos-sdk`.
`scripts/sdk/BUILD.py` runs `scripts/sdk_stage.py` to populate the header tree,
the wrappers, `libexec/`, `share/` (including the CMake integration) and
`wasmos-sdk.conf`; the archives and `crt1.o` inside it are ordinary build edges
(`src/libc/BUILD.py`, `src/libcbor/BUILD.py`, `src/libsys/BUILD.py`), because every WASM target already
depends on them.

The `wasm32` toolchain profile (`scripts/buildgen/toolchains.py`) compiles the
sysroot objects with the same flags `wasmos-clang` passes for application
sources — they must match, or an archive object and its caller would disagree
about, for example, `WASMOS_TRACE` — and archives them with `llvm-ar`.
`./configure` fails when `llvm-ar` is absent.

## CMake integration

The staged SDK ships a CMake toolchain file for out-of-tree applications
(`scripts/sdk/WASMOSToolchain.cmake` and `scripts/sdk/Platform/WASMOS.cmake`,
staged under `share/cmake/WASMOS/`); the in-tree build does not use it.

```bash
cmake -DCMAKE_TOOLCHAIN_FILE=$WASMOS_SDK/share/cmake/WASMOS/WASMOSToolchain.cmake ..
```

`CMAKE_SYSTEM_NAME` is `WASMOS` and the platform module beside the toolchain file
describes it. It is deliberately not `Linux`. Because the driver's output is a
WebAssembly module rather than a host executable, the toolchain file sets
`CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY` so CMake's compiler probe does not
try to run what it builds.

---

## Adding a libc function

1. Declare it in the appropriate `src/libc/include` header and implement it in the
   matching `src/libc/src/*.c`. Do not add a POSIX surface WASMOS cannot honour.
2. If the file is new, add it to `SOURCES` in `src/libc/BUILD.py` — the archive
   is the only place libc is built, so that is the only list. Archive membership
   costs nothing at link time: an object no module references is not pulled in.
   Entry shims are listed in each module's own `guest()` sources; a libc source
   added there would be compiled into that module again.
3. Cover it with a host unit test under `tests/unit/` (`test_libc_*.c` are the
   precedents) and keep the other language bindings in sync where the API is shared
   (repo rule: libc and its wrappers change together).

## Debugging linking problems

- **`undefined symbol: X`** — with `--allow-undefined` gone this is the expected
  failure for a missing source file or a stub that never got linked. Find which
  object defines `X` and add it to the link, rather than reaching for
  `--allow-undefined`.
- **The spawn is refused with `proc_spawn.UNKNOWN_HOSTCALL`** — the module imports a
  function the runtime does not provide; the kernel logs the import by name.
  `wasmos-inspect` the module and compare its import list against
  `abi/generated/docs/hostcalls.md`.
- **A mapping host call returns `WASMOS_ERR_LINMEM_NO_WINDOW`** — the window does not
  fit below the module's `[link] max_memory`.
- **A package runs its JIT path instead of its AOT binary** — the binary was packed
  under another host-call ABI tag. Repack the application; an in-tree package is
  rebuilt by `ninja`.

## Inspecting generated WebAssembly

```bash
wasmos-inspect hello.wasm       # imports, exports, section shape
wasmos-inspect hello.wap        # container header, then the module
```

`tests/test_sdk_abi.py` turns this into an assertion: every import must be a
`wasmos.*` name declared in `abi/hostcalls.yaml`, exports must be exactly `memory`
plus the entry, and a C module must reach no WASI import. The allowlist is
deliberate rather than a blanket "no WASI" rule — `abi/hostcalls.yaml` declares two
`wasi_snapshot_preview1` calls on purpose — so the property worth
guarding is that nothing *outside* the declared ABI appears.
