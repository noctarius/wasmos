## Dynamic Libraries: Loadable `dylink.0` Modules

> **Documentation status: Mixed reference and proposal.** Implementation Order
> steps 2 to 6 are in place for WARP, JIT and AOT, on x86_64 and aarch64:
> the loader core, the library package kind, the process manager's NEEDED
> search, and link sets with a shared table and cross-instance calls. Step 7 has
> `libc.wlp` (which carries the service runtime) and `libui.wlp` and `wasmos-clang -pie` for C and
> C++ ([Toolchain and SDK](../toolchain.md)); programs stay statically linked
> unless they opt in, and Explorer does. The Zig, Rust, TinyGo and AssemblyScript drivers build
> fixed-layout main modules that load them. Step 8, `dlopen`, is in place for
> WARP. Step 9 has `libcbor.wlp`, `libvg.wlp`, `libz.wlp`, `libzstd.wlp`,
> `libbz2.wlp`, `liblzma.wlp` and `libcompress.wlp` with bindings in every
> language,
> `libtls.wlp`'s crypto API and TLS client (Native-Backed Libraries), and
> `libterm.wlp`, the terminal emulator, with C and Zig bindings (the vt and
> the graphical terminal load it), and `libvector.wlp`, 2D vector graphics
> built from Rust (Vello's CPU renderer), with a C binding.
> Proposals: `pkg install` of a library into `/user/lib` and the app
> registry's `library` kind (Naming and Search), and a per-library
> shadow-stack size and library assets (Library Packages).

**Related**: [Runtime and Packaging](13-runtime-and-packaging.md) (the `.wap`
container, the runtime, AOT), [libsys and IPC Service Runtime](14-libsys-and-service-runtime.md),
[Process and IPC](09-process-and-ipc.md), [Capability and Policy](10-capability-and-policy.md),
[WARP Ring3 Implementation](31-warp-ring3-implementation.md) (the ring-3
address space a link set lives in), [ABI IDL and Error Model](34-abi-idl-and-error-model.md),
[Toolchain and SDK](../toolchain.md), `libs/SANCTIONED_PATCHES.md` (the WARP
changes this needs).

---

### Goal

A library is built once, shipped as its own package, loaded into every
process that needs it, and updated independently of its consumers -- the
semantics of an ELF `.so`, for wasm guests. A library is precompiled per
architecture like any package, so a consumer pays no JIT cost for it.

### Scope and Non-Goals

- **In scope:** the standard WebAssembly dynamic-linking format,
  tool-conventions `dylink.0`, as produced by `clang -fPIC` and
  `wasm-ld -shared` / `-pie`; a library package kind (`.wlp`); load-time
  linking at spawn and run-time loading with `dlopen`; WARP on x86_64 and
  aarch64, JIT and AOT.
- **Libraries are written in C, C++ or Rust.** Programs in every supported
  language -- C, C++, Rust, Zig, Go (TinyGo) and AssemblyScript -- can load
  them (Consumers in Other Languages). A Rust library is a Cargo crate built
  as a `staticlib` and linked `-shared` (Libraries Written in Rust).
- **No cross-process sharing.** Every process that loads a library gets its
  own instance and its own copy of the library's code and data; invariant #3
  of [Runtime and Packaging](13-runtime-and-packaging.md) ("No shared runtime
  state") holds. Sharing code pages between processes is a possible later
  optimisation, not part of this design.
- **No unloading.** `dlclose` never unloads a library (musl semantics); the
  memory of a library lives until its process exits.
- **No threads or TLS** in a link set: no `--shared-memory`, no `__tls_base`.
- **The system libraries come first.** libc, with the wasm service runtime of
  libsys ([libsys and IPC Service Runtime](14-libsys-and-service-runtime.md)),
  and libui ship as `libc.wlp` and `libui.wlp`; a program in any language
  loads them instead of linking a private copy or a per-language substitute
  (an allocator or string functions of its own). Static linking remains
  supported for any program. CBOR (TinyCBOR, with the package reader of
  `wasmos/wap_meta.h`) and vector images (nanosvg and the TinyVG decoder) ship
  the same way, as `libcbor.wlp` and `libvg.wlp`, and so do deflate, zlib and
  gzip (zlib-ng in zlib-compat mode) as `libz.wlp`, Zstandard (zstd) as
  `libzstd.wlp`, bzip2 (libbzip2) as `libbz2.wlp` and LZMA/XZ (xz-utils'
  liblzma) as `liblzma.wlp`, and one API over all of them with zip archives
  (minizip-ng) as `libcompress.wlp`, libraries a Kconfig switch can leave
  out (`WASMOS_LIB_ZLIB`, `WASMOS_LIB_ZSTD`, `WASMOS_LIB_BZIP2`,
  `WASMOS_LIB_LZMA`, `WASMOS_LIB_COMPRESS`, menu "Libraries").
  `libcompress.wlp` NEEDS `libz.wlp` and the codec libraries the build
  switches on, so a program that names it gets those methods and no others;
  nothing is loaded optionally. The terminal emulator (libtsm and its glue,
  `wasmos/libterm.h`) ships as `libterm.wlp` and only so: libtsm's hash table
  is LGPL-2.1-or-later, so no static archive of it exists: a C consumer links
  `-lterm` as a `-pie` module (the vt, doc 19), and any other names it in its
  manifest (the graphical terminal, doc 20). It has no Kconfig switch, since
  the vt needs it.
  2D vector graphics (Vello's CPU renderer, `wasmos/libvector.h`) ship as
  `libvector.wlp` and only so, behind `WASMOS_LIB_VECTOR` (which needs
  `RUST_ENABLE`): the library carries its own copy of Rust's `core` and
  `alloc`, which a static archive would duplicate in a Rust consumer.
  `libc.wlp` needs no other
  library: everything it calls, its file layer's event loop and request
  futures included, it defines itself, so any link set that holds it loads.
- **Not for bootstrap packages.** `STORAGE_BOOTSTRAP` packages, fs-manager and
  everything in the storage chain that fs-manager depends on are statically
  linked: the process manager reads libraries through fs-manager.

### Vocabulary

- **Main module**: the package's entry module (`wasmos_main` /
  `initialize`).
- **Library**: a `wasm-ld -shared` module. Its first section is a `dylink.0`
  custom section carrying MEM_INFO (memory size and alignment, table size and
  alignment), NEEDED (the libraries it depends on) and optionally EXPORT_INFO
  and IMPORT_INFO.
- **Link set**: a main module and the transitive closure of its NEEDED
  libraries, instantiated into one process against **one linear memory** and
  **one funcref table**. `dlopen` adds to the link set of a running process.
- **Loader**: the kernel component that resolves NEEDED, lays out memory and
  table, binds imports and runs initialisers. It runs inside the runtime's
  `wasm_driver_start`, next to the runtime it drives, and moves with the
  runtime if the runtime moves to ring 3 (Runtime and Packaging, "Target
  Subsystem Delegation Model").

### Library Packages (`.wlp`)

A library is packaged in the same WASMOS-APP container as an application
(`src/drivers/include/wasmos_wap_format.h`), with the file extension `.wlp`
(WASMOS library package) and the flag `WASMOS_APP_FLAG_LIBRARY` (`1u << 8`).
The flag is additive: a kernel that does not know it sees a package with none
of APP/SERVICE/DRIVER set and refuses to spawn it, which is the correct
behaviour for a library, so the container version is not bumped for it.

A library package:

- carries the wasm module, per-architecture AOT entries tagged with the
  host-call ABI and the CPU features their code requires, and the package
  signature, under the same rules as any package
  ([Runtime and Packaging](13-runtime-and-packaging.md), "AOT Binaries");
- has no entry point, declares no capabilities and no regions, is not
  `NATIVE`, and sets none of `WANTS_TTY`, `WANTS_GUI` and `STORAGE_BOOTSTRAP` --
  the parser refuses a library package that does;
- gets a 64 KiB shadow stack when it imports `__stack_pointer`
  (`kLibraryStackBytes`, `src/kernel/warp_driver.cpp`; Memory Layout).

Not implemented: a shadow-stack size named in the library's manifest (the loader
uses the fixed size), and a library reading its own assets. `PROC_IPC_APP_ASSET`
names a process and answers from that process's package, so it does not address a
library's.

The packer refuses an unknown `kind` instead of treating it as an
application, and `kind = "library"` produces a `.wlp`.

### Naming and Search

The **soname** of a library is its package file name: `libtls.wlp`, or
`libtls.3.wlp` where a library keeps incompatible major versions side by
side. The SDK links a library so that its soname is that file name, which
makes every NEEDED entry a consumer carries the literal file name the loader
looks for.

The loader searches, in order:

1. `/wasmos/system/lib`, the system volume's `system/lib`;
2. `/user/lib`, the user volume's library directory;
3. `/examples/lib`, the examples volume's library directory, only in a
   configuration that builds that volume (`WASMOS_EXAMPLES_VOLUME`);
4. the directory of the package that requested the library (for the main
   module, the directory it was spawned from).

The fixed directories are `k_pm_lib_dirs`
(`src/kernel/process_manager_lib_search.c`). There is no search-path
environment variable; [System Volumes and Search
Paths](42-system-volumes-and-search-paths.md) proposes `LIB_PATH`, which
replaces the interim `/examples/lib` entry (#1262). A NEEDED
name containing `/` is refused. The system directory comes first, so an installed library cannot
replace a system library of the same soname. Only a library's absence from a
directory moves the search on; an entry that is there but cannot be read as a
package fails the spawn. A boot module loads no library: its NEEDED names are
searched for nowhere, and a dynamically linked boot module is refused.

**Proposed, not implemented:** `pkg install` installs a `.wlp` the way it installs
an application, with the same trust check and the same `apps.install`
entitlement, into `/user/lib` instead of `/user/apps`; `pkg remove` removes it.
The app registry lists an installed library with the `library` kind and never
offers it as something to launch or to open a file with. `pkg` and `appreg` handle
only `/user/apps`; a library reaches `/user/lib` by being copied there.

### The Link-Set Profile

`dylink.0` permits more than the loader implements; the profile is the subset
every link set obeys. The loader validates it and refuses a violation with a
named error (Errors).

1. **One memory, one table.** The memory and the funcref table belong to the
   link set and are imported by every module, the main module included. Data
   segments are active, element segments use flag 0, there are no passive
   segments and no reference-types instructions. Every data segment of a
   position-independent module (a library, or a position-independent main
   module) lies in its own data block: its offset is `global.get` of the
   module's `env.__memory_base` import and its end is within the `MEM_INFO`
   size, which is what wasm-ld writes. The runtime copies the segments in the
   kernel at instantiation, so a segment elsewhere would store over memory
   that is not the module's, a read-only transfer-buffer window included;
   such a module is refused with `WASMOS_ERR_DL_DATA_SEGMENT` (#1054). A
   fixed-layout main module's segments are absolute: it owns the memory and is
   instantiated before any window exists.
   A module that is not the main module must import the memory and the table
   and define neither; a library that imports no memory is refused with
   `WASMOS_ERR_DL_UNSUPPORTED` as outside the profile (`dylink.c`), so a test
   library needs a data segment or a memory reference to import it.
2. **Imported mutable globals are bound by value.** `GOT.mem.*` and
   `GOT.func.*` are written once by the loader before any code of the module
   runs and never change afterwards: binding is eager, there is no lazy GOT.
3. **One shadow stack per module.** `__stack_pointer` is bound by value like
   any GOT entry: each module gets its own shadow-stack region inside the
   shared memory. Shadow stacks are used LIFO within a module, a pointer into
   any of them stays valid in the shared memory, and no wasm `setjmp` crosses a
   module boundary, so a call from one module into another needs no
   stack-pointer hand-over. The profile therefore has no shared mutable
   global.
4. **Base globals are bound at instantiation.** `__memory_base` and
   `__table_base` are immutable imports whose values the loader supplies when
   it instantiates the module; no compiled code depends on them, so one AOT
   build of a library serves every load address.
5. **One allocator per link set.** `libc.wlp` provides `malloc`, `free`,
   `calloc` and `realloc`; a main module that defines them (libc linked
   statically) interposes on them by the resolution order (Symbol
   Resolution), and a main module whose language runtime owns its heap hands
   `libc.wlp` that runtime's allocator (Consumers in Other Languages). Only
   the module that provides the allocator executes `memory.grow`.
6. **A trap anywhere ends the process.** A trap in any module of a link set
   terminates the process, as a trap in a single module does today; no trap
   crosses a module boundary to a handler.

### Memory Layout

The loader places every module of the link set in the one linear memory.

**Position-independent main module** (C and C++, linked `-pie`), low to high:

```
0            null guard
             main shadow stack
__memory_base(main)    main data and bss
__memory_base(lib 1)   library 1 data and bss   (aligned per its MEM_INFO)
             library 1 shadow stack
...          further libraries in load order
__heap_base            heap (owned by the allocator)
```

The loader provides the main module's `__heap_base` and `__heap_end` after the
last load-time library, so libc's allocator never hands out library memory.

**Fixed-layout main module** (every other language, and C or C++ without
`-pie`, see below): the main module's data, stack and `__heap_base` are fixed
at link time. The SDK links such a main module with a **library region** of
`[link] library_region` bytes (from its manifest) below its data, and the
module exports `__global_base`, where its data starts and the region ends. The
region starts at 1024 (`wasm-ld`'s default global base) for a module whose
shadow stack follows its data or that has none (AssemblyScript), and at the
top of the shadow stack for a module linked stack-first (Zig, Rust and TinyGo,
and C where its `wasm-ld` places the stack first; the stack is
`[0, stack size)`), which exports `__stack_pointer` to say so. Every SDK
driver whose language has a linear-memory shadow stack exports a
fixed-layout main module's `__stack_pointer`, wherever its stack lies
(AssemblyScript's `--runtime minimal` has none); it is the cell the coroutine switcher switches and WARP bounds
([Coroutines](32-coroutines-futures-promises.md), §52.3). No data segment covers the region.
The loader places load-time libraries and their shadow stacks inside it and
refuses the link set with a layout error when they do not fit.

The libraries' `__heap_base` and `__heap_end` (libc's allocator) are the
fixed-layout main module's own heap: from the `__heap_base` it exports to the
end of its initial memory. A fixed-layout main module that exports no
`__heap_base` gives them an empty heap at the end of its initial memory, from
which the allocator takes only pages it grows the memory by.

**Libraries loaded with `dlopen`** take their data and their shadow stack from
`calloc`, so the allocator remains the sole owner of the memory above
`__heap_base`.

Every module's data range is zero when the module is handed it: a library
whose only data is bss has no start function to clear it.

### Table Layout

Slot 0 is the null entry. The main module's elements start at its
`__table_base` (1 for a position-independent main module; the linked layout of
a fixed-layout one); each library's elements are appended in load order at its
own `__table_base`. `dlopen` grows the table.

### Symbol Resolution

Resolution is global and ordered like ELF's: the main module, then the
libraries in breadth-first NEEDED order; the first definition wins and a
later module may interpose on an earlier one's import. Only a symbol no module
defines falls through to the host-call table (`abi/hostcalls.yaml`), so a
library such as `libc.wlp` defining `abort` takes precedence over the `env`
host call of the same name. A function import binds only to a definition of
the identical signature.

An unresolved non-weak symbol fails the load with a named error; an
unresolved weak symbol binds to 0.

### Initialisation

Each module is initialised in three steps: its start function, when it has
one (`__wasm_init_memory`, which copies its data segments and clears its bss),
then `__wasm_apply_data_relocs`, then `__wasm_call_ctors`; a library exports
both functions when it has relocations or constructors to run. A
position-independent main module exports its `__wasm_apply_data_relocs`
(`wasmos-clang -pie` links with `--export-dynamic`), so `wasm-ld` leaves the
call to the loader, which makes it; the main module's constructors are its
entry's (`crt1`) to run. Modules are initialised dependencies first, in
reverse topological order over NEEDED, and the main module last. NEEDED may
contain cycles, as ELF allows; the modules of a cycle are initialised in load
order. There are no destructors at exit (the SDK builds with
`-fno-use-cxa-atexit`).

### Libraries Written in Rust

A Rust library is a Cargo crate of crate type `staticlib`, built by
`cargo_wasm_module` (`scripts/buildgen/wasmos_rules.py`) and packed like any
other library:

- cargo builds it for `wasm32-unknown-unknown` with `-Zbuild-std=core,alloc,
  compiler_builtins`, so `core` and `alloc` are compiled from the toolchain's
  `rust-src` with the crate's flags: `-C relocation-model=pic` (no prebuilt
  `core` for wasm32 is position-independent) and
  `-Zdefault-visibility=hidden`, which keeps every symbol but the crate's
  `#[unsafe(no_mangle)] extern "C"` functions out of the export list and out of
  `GOT` entries. The release profile is fat LTO, one codegen unit and
  `panic = "abort"`; the panic handler is `unreachable`, so a panic traps the
  process;
- `wasm-ld -shared --whole-archive` links the archive with the flags of a C
  library, against `libc.wlp`, which becomes its only NEEDED entry;
- its global allocator is `libc.wlp`'s `malloc` (`wasmos-libc-alloc`,
  `src/shared/rust/libc_alloc`), the one allocator of the link set (The
  Link-Set Profile): a layout aligned to at most 16 bytes is one `malloc`
  block, and a larger alignment takes an over-sized block whose address is
  kept in the word below the pointer handed out. `alloc_zeroed` is `calloc`.
  Allocation failure traps (`handle_alloc_error`);
- the resulting module imports the link set's memory, table, `__stack_pointer`,
  `__memory_base` and `__table_base`, the `libc.wlp` functions it calls, and
  the main module's functions it declares; nothing of `core` is imported or
  exported.

Two unstable flags (`-Zbuild-std`, `-Zdefault-visibility`) are needed. The
build uses a pinned stable release with `RUSTC_BOOTSTRAP=1`
(`RUST_LIBRARY_TOOLCHAIN` in `scripts/buildgen/toolchains.py`), as
Rust-for-Linux does, rather than a pinned nightly: a stable release always
ships `rust-src`, `clippy` and `rustfmt`, which a given nightly may lack, and
its behaviour under those two flags does not move until the pin does. Modules
`wasmos-rustc` builds (Rust main modules) use the configured `rustc` of any
release.

The crates.io dependencies are read offline (`cargo --offline --locked`) from
a vendor set, `.cache/cargo-vendor/rust-<release>-<key>`
(`scripts/fetch_cargo_vendor.py`, ninja target `cargo-vendor`), that the build
directory links as `cargo/vendor`. A set is named by its key (the release and
every crate's manifest and lockfile) and never changed once filled, so the
worktrees of a checkout share sets without disturbing each other. It also
holds the crates.io dependencies of the release's standard library, which
`-Zbuild-std` resolves through the same source replacement. A missing
toolchain piece (the pinned release, `rust-src`, a set to vendor without
network access) fails the build of each Rust library with a message naming
it; nothing is left out silently. A tree configured with
`--set RUST_ENABLE=n` builds no Rust library and needs none of it. CI installs
the release with `.github/scripts/install-rust.sh` and caches the vendor
directory under the set's key.

`libvector.wlp` (`src/libvector`, `wasmos/libvector.h`) is the first such
library: `vello_cpu` 0.5.0 behind a flat C API of canvases (path building,
solid and linear-gradient paint, stroke, fill rule, transform, render,
pixels) and fonts (TrueType from memory, advance measurement, filled glyph
runs: one glyph per character, no shaping or hinting). wasm32 without
`simd128` selects `fearless_simd`'s scalar level, so a scene renders to the
same bytes on every architecture and on a host build of the crate at that
level (`tests/test_libvector.py`). Arguments it refuses answer
`WASMOS_ERR_VECTOR_*` codes or `WASMOS_INVAL` (Errors). The `rust_wlp`
example (`examples/rust/rust_wlp`, `librustwlp.wlp`) exercises the rest of
the profile from Rust: a constructor, a mutable static, function pointers in
both directions, the allocator at both alignments, and `core::fmt`.

### Consumers in Other Languages

A library is a C, C++ or Rust module with a C ABI; a program in any supported
language may load it. A consumer that is not C or C++, or a C or C++ program linked without
`-pie`, has a **fixed-layout main module**:

- it is linked without `-pie`, with the library's functions left as `env`
  imports (`--unresolved-symbols=import-dynamic`) or declared as imports in
  the language's own syntax. `wasmos-zig` links such a module with
  `--import-symbols`, so the functions its C sources call are imported too;
  `wasm-ld`, which Zig links with, then resolves undefined data to address 0
  instead of refusing it, so the driver first links the module's C objects
  alone with only their functions imported (`--import-undefined`) and refuses
  the module when data is left undefined;
- it reaches a library's data only through the library's functions: code that
  is not position-independent addresses data at link-time addresses, which no
  library has;
- it names its libraries in its manifest, as `[libraries] needed =
  ["libfoo.wlp"]`, because `wasm-ld` refuses a library as an input to a link
  without `-pie`; the SDK driver writes that list into the module's `dylink.0`
  NEEDED subsection, so the loader reads one NEEDED list for every module;
- it reserves a library region (Memory Layout) and exports `__global_base`,
  and `__heap_base` when `libc.wlp`'s allocator manages its heap;
- it exports its funcref table, which is the link set's: the libraries call
  its elements through it;
- it links no archive whose library it names: a C main module that names
  `libc.wlp` takes the math functions `libc.wlp` does not define from the
  position-independent `libm.a`, and reaches no library data: `stdin`,
  `stdout` and `stderr` are calls to `__wasmos_stdin()`, `__wasmos_stdout()`
  and `__wasmos_stderr()` (`stdio.h`, C11 7.21.1), not data symbols;
- its link set holds one C library and one service runtime: a main module
  whose link set loads `libc.wlp` -- named, or needed by a library it names
  (`libcbor.wlp`, `libvg.wlp` and `libui.wlp` all need it) -- links no
  `libc.a` and compiles none of the runtime sources of `src/libsys/wasm`,
  `src/shared/coroutines` and `src/shared/libsys`
  (`coroutines_wasm.c`, `coroutines_core.c`, `event_loop.c`,
  `ipc_future_wasm.c`, `service_runtime_wasm.c`,
  `svc_watch.c`, `sysfs_owner.c`). `libc.wlp` calls its own copy of
  the runtime, so a second copy in the module keeps state of its own that
  `libc.wlp` never sees, and a second `malloc` would manage the heap
  `libc.wlp`'s allocator manages. The SDK drivers count `libc.wlp` as named
  when a named system library needs it (`scripts/sdk_needed.py`), and
  `wasmos-clang`, `wasmos-zig` and `wasmos-rustc` refuse a runtime source
  handed to them for such a module;
- its allocator: a C, Zig or Rust main module uses `libc.wlp`'s. TinyGo's and
  AssemblyScript's runtimes own the memory above `__heap_base` and grow it by
  bumping through every page up to `memory.size`, which would overwrite a
  second allocator's pages; the SDK driver therefore exports the runtime's
  allocator as `__wasmos_app_malloc`, `__wasmos_app_free` and
  `__wasmos_app_realloc`, and `libc.wlp`'s `malloc`, `free`, `calloc` and
  `realloc` forward to them when the main module exports all three. `libc.wlp`
  reaches them through `GOT.func` entries rather than function imports, so a
  link set without them leaves its AOT binary valid. Allocation failure then
  traps instead of returning NULL. TinyGo's exports serve the Go heap's C
  blocks, which `free` puts on per-size-class free lists for reuse
  (`src/libc/go/heap.go`), so a library that allocates per call holds a
  bounded amount of memory. Like `libc.wlp`'s own heap, the runtimes'
  heaps skip pages the kernel committed for a transfer-buffer mapping: TinyGo's
  through `src/libc/go/heap.go` (`-gc=custom`), AssemblyScript's because TLSF
  (`--runtime minimal`) adds each growth as a region of its own (#695 names
  the orderings this still depends on);
- an AssemblyScript main module binds asc's `abort` to its own handler: an
  `env.abort` import would bind to `libc.wlp`'s `abort`, of another
  signature, and refuse the link set.

Calls from the main module into a library and callbacks from a library into
the main module go through the shared table like any cross-module call.

A library a program in any language loads has a flat C API of handles,
scalars and `(pointer, length)` buffers, which every language binds without a
shim, and the SDK ships the binding beside the C header. `libcbor.wlp`
(`wasmos/libcbor.h`) and `libvg.wlp` (`wasmos/libvg.h`) are bound as
`libcbor.zig` / `libvg.zig`, the `wasmos::libcbor` / `wasmos::libvg` Rust
modules, and Go and AssemblyScript files the drivers stage only for a module
that names libraries (`src/libc/go/library`, `src/libc/assemblyscript/library`).
The binding of a library a Kconfig switch can leave out is staged only when
the tree builds it: `libz.wlp` (`wasmos/libz.h`) is bound as `libz.zig`, a
Rust module the program declares beside `wasmos` (`mod libz;`), and the Go
and AssemblyScript files of the same name; a program in C may instead call
zlib's own API (`zlib.h`), which `libz.wlp` exports unchanged. `libzstd.wlp`
(`wasmos/libzstd.h`, `libzstd.zig`, `mod libzstd;`, and the Go and
AssemblyScript files of the same name) is bound the same way and exports
zstd's own API (`zstd.h`), and so are `libbz2.wlp` (`wasmos/libbz2.h`,
`libbz2.zig`, `mod libbz2;`), which exports libbzip2's (`bzlib.h`), and
`liblzma.wlp` (`wasmos/liblzma.h`, `liblzma.zig`, `mod liblzma;`), which
exports liblzma's (`lzma.h`). `libcompress.wlp` (`wasmos/libcompress.h`,
`libcompress.zig`, `mod libcompress;`, and the Go and AssemblyScript files of
the same name) exports its own API only, not minizip-ng's. `libterm.wlp`
(`wasmos/libterm.h`) is bound as `libterm.zig`, staged for every Zig module
(TODO(#1207): no Rust, Go or AssemblyScript binding), and exports its own API
and libtsm's (`libtsm.h`, not staged). `libvector.wlp` (`wasmos/libvector.h`)
is staged for C and C++ only (TODO(#1301): no Zig, Rust, Go or
AssemblyScript binding).
A library region holds each library's data and its 64 KiB shadow stack:
`libc.wlp`, `libcbor.wlp` and `libvg.wlp` together take about 244 KiB, and the
`dylink_*` examples reserve 384 KiB. A region holds the whole link set, the
libraries a named library needs included: the `libcompress_*` examples name
`libc.wlp` and `libcompress.wlp` and reserve 768 KiB for those two, `libz.wlp`,
`libzstd.wlp`, `libbz2.wlp` and `liblzma.wlp`.

### Loading at Spawn

The process manager collects the link set before the child exists. After it
has read and parsed the main module's package (the deferred path read,
`pm_path_job_t`), it reads the NEEDED list from the module's `dylink.0`
section, reads each library with a further deferred read, and recurses until
the closure is complete; it never waits synchronously. The packages of the
link set are owned blobs of the child's slot and live as long as the runtime.
Each package passes the same admission checks as the main package (signature
and trust, host-call imports); a package that is not a library is refused as
a NEEDED target.

The process manager hands the runtime an ordered module list. The loader in
`wasm_driver_start` validates the profile, plans the layout, instantiates,
binds and initialises; no fetch happens on the child's side. A module that
carries `dylink.0` always starts through this loader: one whose NEEDED list is
empty is a link set of the main module alone.

### `dlopen`

`dlopen` does not involve the process manager. The program reads the library
file itself into a transfer buffer it owns and passes the buffer to the
`dl_load` host call with a request record (`wasmos_dl_load_t`, 168 bytes:
version, soname, the offered data block, and the answer; ten 32-bit words, then
`soname` and `needed` of `WASMOS_DL_SONAME_MAX`, 64, bytes each). The kernel copies the
package, validates it, and answers what is still missing, one item per call:

- `WASMOS_DL_NEED_LIBRARY`, naming the first NEEDED soname the link set has not
  loaded. libc's `dlopen` loads that library first, by the same steps, then
  calls again. A NEEDED cycle among libraries being loaded fails with
  `WASMOS_ERR_DL_NEEDED_CYCLE`: a library is linked only once everything it needs is
  loaded, so a cycle loads at spawn only.
- `WASMOS_DL_NEED_MEMORY`, with the size and alignment of the library's data
  block (its data and shadow stack). libc takes the block from `calloc`, zeroed,
  and offers it in the next call. A library stays loaded, so the block is never
  freed. The kernel copies the library's data segments into the block while it
  instantiates the library, so the block must lie inside linear memory and
  clear of every window of the process (an xfer-buffer window, read-only or
  writable, a block-buffer window, a mapped region): an offered block that is
  not is answered with `WASMOS_ERR_DL_BAD_REQUEST` and nothing is copied. The
  segments themselves lie in the block by the profile's rule (a library whose
  segments do not is refused with `WASMOS_ERR_DL_DATA_SEGMENT` when `dl_load`
  first reads it), so nothing the copy writes lies outside it ([Transfer
  Buffers & DMA](12-dma-transfers.md), "Read-only windows"; #1054).
- `WASMOS_DL_LOADED`, with the handle and the table slots of the library's
  start function (0 when it has none) and of its `__wasm_apply_data_relocs`
  and `__wasm_call_ctors` (0 when it exports none): `start`, `relocs` and
  `ctors` of `wasmos_dl_load_t` (request version 2). libc calls the three, in
  that order, through those function pointers, in ring 3 like any other call
  of the program: a ring-3 call cannot nest in a host call, and no guest code
  runs in ring 0. A trap in them is a trap in the program's own call and ends
  the process. The start function's slot is a table slot like a GOT.func
  entry's, found by the body offset the compiled binary records for the start
  function (`WasmModule::getStartFunctionBodyOffset`,
  `libs/SANCTIONED_PATCHES.md`). A library whose start function is an import
  rather than a function it defines has no such offset and is not supported:
  `dl_load` fails with `WASMOS_ERR_DL_UNRESOLVED`.

Linking appends the library to the running link set as one more member: its
own member window, call stubs, GOT and table entries appended in load order,
then the table's entry count raised last. A soname the link set has loaded
answers its handle without reading the buffer; a call with buffer 0 only asks,
and a library not loaded answers `NEED_LIBRARY` naming itself, so a repeated
`dlopen` reads no file. A failure after the library's instance exists retires
the member: its table entries are cleared to the null entry, its GOT entries and
stubs are taken back, and its instance and package stay the link set's until
teardown with no way to reach them.

The two initialisation functions run in ring 3 from libc rather than from the
host call because a ring-3 call into the guest cannot nest inside a host call.
Libraries loaded together are initialised dependencies first, since each
`dlopen` of a NEEDED library returns before the library that needs it is
linked.

`dlopen` takes a name containing `/` as a path; a bare soname is searched for
in `/wasmos/system/lib`, then `/user/lib`, then, in a configuration that builds
the examples volume, `/examples/lib` (`k_dl_dirs`, `src/libc/src/dlfcn.c`, the
loader's fixed directories), and a library a dlopened library needs also in
the directory that library was read from. As at spawn, only a
library's absence moves the search on. `dlopen(NULL)` returns `RTLD_DEFAULT`.

`dl_sym` looks up an export. With the handle of a library it searches that
library and the libraries it needs, breadth-first; with `RTLD_DEFAULT`
(`WASMOS_DL_MAIN`), the whole link set in resolution order. A function's value
is a table slot, granted on first lookup, so it is a C function pointer; a data
symbol's value is its address. Names longer than `WASMOS_DL_SYMBOL_MAX`
(4096 bytes) are refused. There is no `dl_error` host call: libc keeps the
packed code of the last failure, which `dlerror` formats and
`wasmos_dlerror_code` returns. `dlclose` only drops the handle; nothing is
unloaded.

### WARP: One Instance per Module

WARP keeps every per-instance field (its basedata) at a fixed negative offset
from the linear-memory base and bakes the size of that area into the compiled
code, so two instances cannot sit in front of one linear memory at one
virtual address. A link set therefore runs as **one WARP instance per module,
each with its own job memory, and every instance's linear-memory window maps
the same physical frames**. A wasm pointer is an offset from the
linear-memory base, so it designates the same byte in every instance.

Every module is precompiled per architecture; the AOT build of a library
contains no load address:

- immutable imported globals, data-segment and element-segment offsets are
  bound at instantiation instead of folded into the code;
- function imports are left unresolved in the AOT binary and bound at
  instantiation, to a host call or to another instance's export;
- `call_indirect` goes through a table owned by the runtime and shared by the
  link set, whose entries carry the target code, a canonical signature id
  assigned process-wide, and the target instance; a call into another
  instance switches the instance state (linear-memory base, job memory,
  memory size) and restores it on return, and hands the callee the call
  chain's trap-unwind target;
- every module of a link set keeps its globals in memory, none in a
  register, so every instance has one internal calling convention;
- `memory.size` and `memory.grow` go through one memory-size cell shared by
  the link set, and the maximum size comes from the link set, not from the
  module.

`warp_aot --link-set-member` builds a member's AOT binary; the packer passes
it for a module that carries `dylink.0` or a manifest that names
`[libraries] needed`. Every function import the host-call table names is
compiled as that host call, and every other one is bound at load to another
member's export. The kernel compiles a member at load instead of using its
AOT binary when the binary is not a link-set member of the runtime's binary
layout, when it requires a CPU feature the system does not offer (its package
record or WARP's record in the binary names one outside
`wasm_driver_cpu_features()`), when the link set binds a host-call name to
another member's definition (interposition), or when a weak function import
stays unresolved; it logs which binary each member runs. Every member, AOT or
compiled at load, may mix with the others: the LSE and the loop forms of an
atomic read-modify-write interoperate on one location.

A link set holds at most 32 libraries besides the main module
(`WARP_R3_MEMBER_MAX`).

The kernel gives a link set one ring-3 address space holding every
instance's code and linear-memory window; a commit in one window is visible
in all of them. The per-process bookkeeping of the WARP integration (bound
module, linear-memory publication on context switch, teardown) covers the
whole link set. The changes to WARP itself are sanctioned in
`libs/SANCTIONED_PATCHES.md`.

The main module's linear memory owns the frames, in its linmem slot. A
library instance has a slot of its own whose linear-memory pages alias the
main slot's frames (`linmem_slot_alias`), and its ring-3 window is published
from that slot. Every change of a main-slot frame under a live block (a
transfer-buffer, block-buffer, DMA or `phys_map` window placed or detached,
`warp_linmem_place_phys`) re-points the aliases at the main slot's current
frame, in each member slot and its ring-3 window, before the replaced frame is
freed (`warp_linmem_members_follow`, serialised with member growth and release
by `g_member_alias_lock`). An alias left on a frame the main slot gave up
reaches that frame after the allocator hands it out again (#694). Each alias
page holds a reference on its frame: `linmem_slot_alias_set` takes one on the
new frame and returns the old frame with its reference still held, and the
caller drops the old frame's ring-3 mapping before releasing that reference
with `linmem_slot_alias_put` (`linmem_slots.h`), so a frame stays allocated
while any view still maps it. An alias
grants the access of the main-slot page it aliases, in the member's kernel
alias and in its ring-3 window: a page under a read-only window is read-only to
every instance, whether the instance's view reached it before or after the
window was placed, and a store into it from a library instance, its wasm code
or the native code of a native-backed library, ends the process as a store from
the main module does (#1054). Once the window is detached the page is ordinary,
writable linear memory again in every view. The windows
are published once, before any guest code of the link set runs. The start
functions run in ring 3, in initialisation order, once the windows, the stubs,
the table and the memory size are in place, so a start function's import calls
and `memory.size` reach what every other ring-3 call reaches; a trap in one ends
the spawn with `WASMOS_ERR_DL_INSTANTIATE`. The start function of a library
`dlopen` links runs in ring 3 too, called by libc's `dlopen` through its table
slot once `dl_load` has answered `WASMOS_DL_LOADED`.

### Native-Backed Libraries

A library package may carry native code next to its wasm module: one native
payload per architecture, a compiled record of kind
`WASMOS_APP_COMPILED_KIND_NATIVE` (`wasmos_wap_format.h`, package format 15).
The wasm module of such a library is its *facade*: every function it exports
calls into the payload of the same package. Consumers link and call the
library like any other; only the facade knows the code behind it is native.
`src/drivers/include/wasmos_native_lib.h` is the ABI between the two halves
and the kernel.

**Payload.** A self-contained ELF64 shared object (`ET_DYN`) linked at
address 0: no undefined symbol, no dynamic relocation other than the relative
one, a SysV hash table, no segment both writable and executable. Its dynamic
symbol table is its export table. The facade's side of it is one data symbol,
`wasmos_nlib_descriptor`: the fiber count and stack size the library asks for,
and a table of the functions it bridges, each with its name and WARP signature
string. The payload is compiled for the general-purpose registers only
(`-mgeneral-regs-only`). The kernel no longer needs it: every kernel entry
from ring 3 preserves the floating-point and vector registers
([Threading and Lifecycle](08-threading-and-lifecycle.md), "FP/SIMD state").
TODO(#821): payloads keep the flag until the native-backed libraries are
checked without it. `native_lib.c` validates,
lays out and relocates an image and looks its symbols up; it depends on no
runtime and no address space, and `native_lib_map.c` maps an image into a
given root at a given base. The packer validates a payload with the same code.

**Trust.** A payload is native code and runs under the gate an AOT binary
passes: only from a package whose signature the kernel trusts, and only when
it was built against this kernel's `WASMOS_NLIB_ABI_VERSION`
(`wasmos_app_native_select`). There is no bytecode to fall back to: a library
that imports from `wasmos:native` without a usable payload is refused with
`NATIVE_ABSENT` at admission, before a process exists. Native code runs at the
privilege of the process and has its whole address space: the wasm sandbox
does not bound it.

**Binding.** A function a library imports from module `wasmos:native` binds
to the export of that name in the library's own payload (`dylink_resolve`,
`DYLINK_BIND_NATIVE`); the signatures must be equal (`SIGNATURE`), and an
import the descriptor does not name is `UNRESOLVED`. The module is reserved:
no host call and no link-set member defines a symbol in it, and the main
module, which has no payload, cannot import from it. The import is a WARP V2
import bound to a stub in the link set's stub pages
(`arch_warp_r3_write_native_stub`), which replaces the context argument with
the facade's linear-memory base and jumps to the native function. An AOT
binary leaves the import late-bound, as it does a cross-instance call, so a
facade runs from its AOT binary or compiled at load, at spawn and in `dlopen`.

**Address space.** The image of member k's payload lies in the member's
window, 2 GiB above its code (`WARP_R3_MEMBER_NATIVE_BASE(k)`, at most 1 GiB),
with its segments' permissions. Its fiber stacks lie in a region of their own
(`WARP_R3_FIBER_BASE`, 32 MiB per library), each below a page that is never
mapped: native code that overruns a stack faults, which ends the process.
Images and stacks are mapped before the member's first call and freed with the
link set.

**Fibers and callbacks.** Native code does not run on the stack wasm code
runs on, and never calls wasm code. A bridged call enters the payload's
runtime (`src/libnbridge/native`), which runs the function on a free fiber and
returns a status: `WASMOS_NLIB_DONE` with the result in the reply record, or
`WASMOS_NLIB_CALLBACK` with the fiber suspended and the callback's id and
arguments in the record. The facade's loop (`wasmos_nlib_drive`) runs the
callback as ordinary wasm code and resumes the fiber with its result through
the `__wasmos_nlib_resume` import, until the function is done. A callback may
call the library again; the nested call takes another fiber, and
`WASMOS_ERR_NLIB_NO_FIBER` answers a call that finds none. A trap in a
callback ends the process like any trap. A fiber switch preserves the
callee-saved registers of the platform ABI, which WARP relies on across an
import call.

**Memory.** Native code addresses the link set's linear memory through the
facade instance's window, at the base its stub passes, and pointers cross the
bridge as linear-memory offsets. That window maps the pages the facade
instance has itself reached ("WARP: One Instance per Module"), and a ring-3
fault on a page it does not map ends the process. The facade therefore reads
the last byte of the reply record and of every pointer parameter with a
declared length before the call (`wasmos_nlib_touch`), which extends the
window over the range; a range outside the linear memory traps there. The
library's native heap (`wasmos_nbridge_malloc`) lives in linear memory too: it
sub-allocates arenas the facade takes from the link set's allocator through a
reserved callback, so a block native code returns is addressable by wasm code.
The payload's heap blocks therefore lie in the facade's linear memory, and
wasm code that runs during a callback can reach the native payload's in-heap
data, such as mbedTLS's bignum limbs; that is within the privilege of the
process, which its native code already has.

**The library heap.** `src/libnbridge/native/nbridge_heap.c` is a two-level
segregated-fit allocator: free blocks lie in doubly linked lists, one per size
class (one size per class below 1 KiB, eight classes per power of two above),
whose heads and a bitmap of the non-empty ones are native state. Allocation
takes a list head and free merges a block with its free neighbours through
boundary tags, so neither walks a list. The block headers, boundary tags and
links lie in linear memory, which any wasm module of the process can write,
so the heap trusts none of them: every header it reads, links, frees or hands
out lies whole inside the window up to `WASMOS_NLIB_LINMEM_LIMIT`, aligned,
with a sane size; a link names a free block that links back, a boundary tag a
free block of the tagged size, and a freed block is in use. Any other header
ends the process. Lists are never walked, so a rewritten link cannot loop.
Every native write the heap makes therefore lands inside the linear memory: a
rewritten header can misplace blocks there, which wasm code can write anyway,
and never steer a native write outside it. `tests/unit/test_nbridge_heap.c`
checks both halves. A payload's memory functions are libc's
(`src/libc/src/mem.c`), which use the general-purpose registers only.

**Building one.** A library's interface is a `<name>.nlib.yaml` file;
`scripts/gen_native_lib.py` generates the facade (imports, exported wrappers,
callback dispatch) and the payload's thunks, export table and descriptor into
`abi/generated/nlib/<library>/`, checked in and verified by the quality gate.
`native_payload()` and `guest(shared=True, native=...)` in
`scripts/buildgen/wasmos_rules.py` build and pack the two halves; the packer
takes a payload as `--native <arch>=<elf>`. The generated facade is C;
bindings for the other languages call its exported functions.
`examples/c/native_probe` is the reference library and consumer.

**`libtls.wlp`.** mbedTLS 3.6 (`libs/mbedtls`, unmodified) as a native-backed
library, in `src/libtls`, with Ed25519 from Monocypher 4.0.3
(`libs/monocypher`, unmodified). Its crypto API, `wasmos/crypto.h`, is
SHA-256/384/512 and SHA3-256/384/512, HMAC, HKDF, AES-128/256-GCM and
ChaCha20-Poly1305, X25519 and P-256 key pairs and key agreement, deterministic
ECDSA P-256 (RFC 6979), Ed25519 key pairs, signing and verification (RFC 8032),
RSA PKCS#1 v1.5 and PSS verification (any salt, or the hash-length salt TLS
1.3 requires) for moduli of 2048 to 4096 bits, constant-time HMAC
verification, and random bytes. The payload runs all but Ed25519
through the PSA Crypto API (`native/crypto_native.c`), built from
`native/libtls_mbedtls_config.h`:

- keys are bytes in caller-owned buffers; each call imports them as volatile
  PSA keys and destroys them before it returns, so no key, handle or native
  pointer outlives a call or crosses the bridge;
- mbedTLS allocates from the bridge heap through the compile-time
  `MBEDTLS_PLATFORM_CALLOC_MACRO` / `FREE_MACRO` (`wasmos_nbridge_calloc`,
  `wasmos_nbridge_free`); of the C library it links libc's freestanding
  `mem.c`, `string.c` and `ctype.c`, and `native/libtls_platform.c` holds
  the `snprintf` it calls;
- randomness is `MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG`: the payload's
  `mbedtls_psa_external_get_random` calls back into the facade, whose
  callback reads WASI `random_get` (the kernel's CPU entropy) into a heap
  block. Key generation and every elliptic-curve operation with a private key
  draw on it (mbedTLS blinds the scalar multiplication), so where `random_get`
  fails -- an aarch64 host CPU under HVF may have no `RNDR` -- they answer
  `WASMOS_ERR_CRYPTO_NO_ENTROPY`, and hashes, MACs, key derivation, AEAD and
  signature verification still work. `random_get` is the only entropy
  source and the library fails closed, with no fallback generator (the hrng
  service is not a source of `random_get` yet, #649);
- the payload is `-mgeneral-regs-only` like every payload, so it uses neither
  AES-NI nor the Armv8 cryptographic extension: mbedTLS's table-free C AES and
  bignum code;
- `MBEDTLS_HAVE_TIME` is off: the library reads no clock.

mbedTLS 3.6 has no Ed25519, so the payload runs it through Monocypher's RFC
8032 variant, with SHA-512 (`src/optional/monocypher-ed25519.c`, the code the
kernel checks package signatures with), compiled under the payload's flags
and called from `native/crypto_native.c` without PSA:

- the private key is RFC 8032's 32-byte seed in a caller-owned buffer; each
  call copies it to its fiber's stack, because Monocypher's key expansion
  wipes the seed it is given, expands it into Monocypher's 64-byte secret key
  there, and wipes that key (`crypto_wipe`) before it returns. No handle or
  native pointer outlives the call or crosses the bridge;
- signing is deterministic and draws no randomness, so only key generation,
  which the facade makes from `random_get` bytes, needs entropy, and a key
  pair that cannot get it leaves its private-key buffer zeroed;
- verification is RFC 8032's cofactorless equation (5.1.7): it refuses an S
  at or above the group order and accepts an A or R of small order. A public
  key that decodes to no point answers `WASMOS_ERR_CRYPTO_SIGNATURE`, as RFC
  8032 makes it an invalid signature, where ECDSA's off-curve point is
  `WASMOS_ERR_CRYPTO_BAD_KEY`.

The facade (`facade/crypto_facade.c`) initialises the PSA core on its first
call. Bindings: `libtls.rs` (`wasmos::libtls`), `libtls.zig`, and the Go and
AssemblyScript files the drivers stage for a module that names libtls.wlp; a
`-pie` C module links it with `-ltls`. `examples/c/libtls_probe` checks every
primitive against its published known-answer vectors, and the `libtls_*`
examples of the other languages call it through their bindings
(`tests/test_libtls_crypto.py`).

The TLS client, `wasmos/tls.h` (`native/tls_native.c`,
`facade/tls_facade.c`), is mbedTLS's TLS 1.2 and 1.3 client role over the same
PSA core; a session negotiates TLS 1.3 when the server offers it. A session is
a buffer pump, with no I/O and no callbacks into the caller:

- `wasmos_tls_client(host)` opens a session and answers a positive id. The
  payload maps ids to sessions in a slot table grown in the bridge heap;
  each id carries its slot's generation, so a freed id stays refused. The
  session state, its two ciphertext buffers (`WASMOS_TLS_BUFFER` bytes each,
  TLS 1.2's largest record fragment, RFC 5246 6.2.3) and every key and secret
  live in the bridge heap and never cross the bridge. A slot whose generation
  is spent is retired rather than wrapped, so no id is handed out twice;
- the caller moves ciphertext: `wasmos_tls_feed` copies what the transport
  received into the session (a zero length is the transport's end) and
  `wasmos_tls_drain` copies out what the session wrote, which the caller
  sends. `wasmos_tls_handshake`, `wasmos_tls_read`, `wasmos_tls_write` and
  `wasmos_tls_close_notify` run mbedTLS over those buffers and answer
  `WASMOS_ERR_TLS_WANT_READ` or `WANT_WRITE` instead of blocking; the caller
  drains after every call. A fatal code latches: every later handshake, read,
  write and close_notify answers it, while feed and drain go on so that a
  queued alert still leaves. After this side's close_notify, a write and a
  second close_notify answer `WASMOS_ERR_TLS_CLOSED`;
- verification is always on and needs a host, which the server's
  certificate must name and which must chain to a trust anchor. A DNS name
  is sent as SNI (RFC 6066, 3) and matched by mbedTLS against the DNS
  subjectAltNames, else the common name. An IPv4 literal (decimal octets,
  no leading zero) is sent as no SNI,
  which RFC 6066 forbids for an address; mbedTLS 3.6 sends one for any host
  it checks, so the session turns its name check off and a verify callback
  of its own requires an iPAddress subjectAltName equal to the address. An
  empty, over-long or IPv6 host is refused. `MBEDTLS_HAVE_TIME` is off, so
  no certificate date is checked (#254);
- the trust store is per process and starts empty, so a session opened
  before any anchor is loaded answers `WASMOS_ERR_TLS_NO_TRUST`.
  `wasmos_tls_trust_pem` adds a PEM bundle or one DER certificate.
  `wasmos_tls_trust_system_async` loads the system trust store, the CA
  roots the keyring reads from `/wasmos/system/net/certificates/ca-certs.pem`
  ([Drivers and Services](15-drivers-and-services.md), "The keyring's TLS CA
  roots"), without blocking: an `SVC_IPC_LOOKUP_REQ` for `keyring`, then a
  `KEYRING_IPC_CA_ROOTS_REQ` sent on the same IPC future record from its reply
  predicate (`wasmos/libsys.h`), both answered on the caller's event loop.
  Only an endpoint whose process holds `keyring.register` is asked
  (`ipc_endpoint_has_cap`); another answers `WASMOS_ERR_TLS_TRUST_SOURCE`. The
  facade acquires a 192 KiB transfer buffer and lends the keyring WRITE on it
  for the request; a store larger than that is answered with its size, and the
  facade asks once more with a buffer of that size.
  `wasmos_tls_trust_system_finish` unborrows the keyring's grant, so the store
  it checks is the store it reads, maps the buffer, checks the header and
  every table entry before it uses any (`tls_ca_store_check`,
  `src/libtls/facade/tls_ca_store.h`), passes each root to
  `libtls_trust_der`, which copies it into the library heap with
  `mbedtls_x509_crt_parse_der`, and releases the buffer. A root mbedTLS cannot
  parse is skipped. Only a load that adds a root marks the process loaded; a
  later load then answers the same count without asking, with a future
  settled when it is returned. `wasmos_tls_trust_system_finish` answers
  `WASMOS_ERR_TLS_PENDING` before the future settled.
  `wasmos_tls_trust_system_cancel` abandons a load whose answer does not
  come: the future stops tracking the reply and rejects with
  `WASMOS_ERR_TLS_CANCELLED`, the keyring's grant is unborrowed and the
  buffer released, and the library's record of the load is freed. When no keyring is
  registered, it has ended, its store is malformed or it holds no root, the
  load answers `WASMOS_ERR_TLS_NO_TRUST`; nothing falls back to reading the
  bundle in the process. The other languages' bindings do not reach the C event
  loop, so their callers pass a bundle to `wasmos_tls_trust_pem` (#1045).
  mbedTLS parses a PEM bundle certificate by certificate and keeps every one
  it can parse, which is the filtering net-stack applies before lwIP sees the
  bundle (`net_stack_filter_ca_pem`);
- neither session tickets nor renegotiation are built: a TLS 1.3
  NewSessionTicket is read and dropped, and a TLS 1.3 KeyUpdate from the
  server ends the session (`WASMOS_ERR_TLS_PROTOCOL`), which mbedTLS 3.6 does
  not implement. There is no client certificate and no server role.

`wasmos/tls_net.h` drives a session over a connected net-stack TCP socket
(`wasmos/net.h`, [Networking](22-networking-virtio-net-and-stack.md)), C only
(static inline): `wasmos_tls_net_pump` moves ciphertext between the session
and the socket's rings without waiting or dequeuing a message, for event-loop
code that waits on the socket's endpoint itself; `wasmos_tls_net_handshake`,
`_read`, `_write` and `_close` loop over the pump and wait on the socket's
reply endpoint. Each answers `WASMOS_ERR_NET_RESET` once net-stack has reset
the connection, since a reset ring is never drained again -- but only after
the bytes that arrived before the reset were fed to the session, so the
peer's last data, close_notify or alert decides the result. A full TX ring
-- and, in `_close`, one not yet empty -- is waited on through net-stack's
`NET_IPC_TX_SPACE_NOTIFY`, which answers a wait for room the helper arms in
the ring header before it reads the ring again. Each write to the TX ring
rings net-stack's TX doorbell, a notification no full queue refuses
([Networking](22-networking-virtio-net-and-stack.md), "Doorbells and
wakeups"); a refused ring (net-stack is gone) is kept on the socket and
returned by every later call. The bindings of
the other languages cover `wasmos/tls.h`. `examples/c/libtls_client` fetches
a page and runs an echo through both forms, and
`tests/test_libtls_client_e2e.py` runs it against host servers pinned to TLS
1.2 and to TLS 1.3: by address and by DNS name, with an untrusted chain and
mismatched names, a 256 KiB echo checked on both ends, and a server that
resets the connection mid-transfer. A
handshake draws randomness, so where `random_get` fails it answers
`WASMOS_ERR_CRYPTO_NO_ENTROPY`. A TLS 1.3 handshake with an RSA-2048 server
uses about 4 KiB of its fiber's stack, TLS 1.2 about 2 KiB.

net-stack keeps its own static mbedTLS.

### Trust and Capabilities

A library runs with the capabilities of the process that loads it and
declares none of its own. Signature and trust rules apply to each package of
the link set individually: AOT code of a library is used only when that
library's package is trusted.

### Errors

Failures are packed codes in the `dl` domain (id 40) of `abi/errors.yaml`,
`WASMOS_ERR_DL_<name>` in C:

| Name           | Failure                                                      |
|----------------|--------------------------------------------------------------|
| `NOT_FOUND`    | a NEEDED library is in none of the search directories        |
| `BAD_FORMAT`   | a module or its `dylink.0` section does not parse            |
| `UNSUPPORTED`  | profile violation: a feature the loader does not implement   |
| `UNRESOLVED`   | no module defines a non-weak import, or `dl_sym` finds no such export |
| `SIGNATURE`    | a function import binds to a definition of another signature |
| `LAYOUT`       | the libraries' data, shadow stacks or table entries do not fit |
| `NOT_LIBRARY`  | the package is not a library package                         |
| `RUNTIME`      | deprecated, returned by nothing (#516)                       |
| `INSTANTIATE`  | the runtime could not compile or instantiate a member        |
| `NOT_LINK_SET` | `dl_load` or `dl_sym` from a program that is not a link set  |
| `BAD_HANDLE`   | `dl_sym` names a handle the link set does not have           |
| `BAD_REQUEST`  | the `dl_load` request record is malformed                    |
| `NEEDED_CYCLE` | `dlopen` of a library whose NEEDED list leads back to itself |
| `NATIVE_ABSENT` | a library imports from `wasmos:native` and its package has no native payload this kernel runs |
| `NATIVE_IMAGE` | a native payload or its descriptor is malformed              |

Failures of a bridged call at run time are packed codes in the `nlib` domain
(id 46), `WASMOS_ERR_NLIB_<name>`: `NO_FIBER` (every fiber is in use),
`BAD_FIBER` (a resume or abandon names no suspended fiber), `BAD_POINTER` (a
pointer argument or the reply record lies outside the linear memory) and
`BAD_CALLBACK` (the native code asked for a callback the facade does not
have).

`libtls.wlp`'s crypto API answers packed codes in the `crypto` domain (id 48),
`WASMOS_ERR_CRYPTO_<name>`: `BAD_ARGS`, `BUFFER_TOO_SMALL`, `UNSUPPORTED`,
`BAD_KEY` (a key that does not import), `AUTH` (an AEAD or HMAC tag that
does not authenticate; an AEAD open writes no plaintext), `SIGNATURE`,
`NO_ENTROPY`, `NO_MEMORY`, `FAILED` and `WEAK_KEY` (an RSA modulus under
2048 bits). Its TLS client answers those four library-wide conditions with
the same crypto codes, and the rest in the `tls` domain (id 49),
`WASMOS_ERR_TLS_<name>`: `WANT_READ` and `WANT_WRITE` (not failures: the
session waits for ciphertext or for room to write it), `BAD_SESSION`,
`NO_TRUST`, `CERT_UNTRUSTED`, `CERT_HOSTNAME`, `CERT_INVALID`, `HANDSHAKE`,
`ALERT` (the peer's fatal alert), `PROTOCOL`, `CLOSED` (the peer's
close_notify) and `EOF` (the transport ended without one).

`libvector.wlp` answers packed codes in the `vector` domain (id 57),
`WASMOS_ERR_VECTOR_<name>`: `SIZE` (a canvas edge of 0 or above
`WASMOS_VECTOR_MAX_PX`, or more than `WASMOS_VECTOR_MAX_BYTES` of pixels),
`NO_POINT` (a segment or close with no current point), `GRADIENT` (fewer
than two stops, or offsets outside 0..1 or not ascending), `FONT_INVALID`
(font bytes that do not parse as a TrueType or OpenType font),
`TEXT_INVALID` (text that is not UTF-8) and `RANGE` (a coordinate, radius,
width, font size or gradient point, or the transformed extent of a fill,
stroke or text run, beyond `WASMOS_VECTOR_MAX_COORD`, 2^24 pixels). A NULL
argument, a non-finite number, a negative size and an unknown join, cap or
fill rule are `WASMOS_INVAL`. A refused call changes nothing. The bounds
exist because a panic ends the process: kurbo cuts a shape into a number of
segments that grows with its size, and vello_cpu sizes pixmaps in `usize`,
so an unbounded finite argument would allocate without end or overflow.

### ABI

- `WASMOS_APP_FLAG_LIBRARY` in `wasmos_wap_format.h`; packer
  `kind = "library"`.
- Host calls `dl_load` and `dl_sym` in `abi/hostcalls.yaml`, with the
  request record `wasmos_dl_load_t` and the `WASMOS_DL_*` constants in
  `wasmos/api.h`. Adding them changed the host-call ABI tag, so AOT entries
  packed earlier fall back to JIT until repacked.
- libc `dlfcn.h`: `dlopen`, `dlsym`, `dlerror`, `dlclose` (`dlclose` only
  drops the handle), `RTLD_DEFAULT`, and `wasmos_dlerror_code`.
- SDK: `wasmos-clang -shared` for a library (`-fPIC`, default visibility,
  `wasm-ld -shared --experimental-pic --unresolved-symbols=import-dynamic`,
  `__wasm_call_ctors` exported, exports kept, no initial or maximum memory, no
  `crt1.o`, no libc); `[link] library_region` and `[libraries] needed` for a
  fixed-layout main module; `-pie` for a C or C++ main module that uses
  libraries, which links a position-independent `crt1.o` and `libm.a`
  (`lib/pic` in the sysroot, which also holds position-independent tinycbor,
  nanosvg, TinyVG and Monocypher archives for `-l<name>`) and takes the C library and the service runtime
  from `libc.wlp`; the library-region and allocator-export defaults
  for the other languages' SDK drivers.
- Build: `guest(..., shared=True)` in `scripts/buildgen/wasmos_rules.py`
  builds `<name>.wlp`; the module file a consumer links against is named
  `<name>.wlp` as well, so `wasm-ld` writes that name into the consumer's
  NEEDED list. `cargo_wasm_module` builds a Rust library's module from its
  Cargo crate (Libraries Written in Rust).

### Toolchain

CI and local builds use LLVM 22; LLVM 20, which built the checked-in
`test_dylink` fixtures, emits identical libraries. A `-pie` main module
imports `GOT.mem.__heap_base` and `GOT.mem.__heap_end`, so the loader supplies
both. A library with no initialised data has no start function.

### Open Questions

None. The two questions the design started with are settled:

- Instance switching on a direct call goes through a cross-instance call stub the
  kernel writes per bound import (`arch_warp_r3_write_call_stub`, 128 bytes per
  stub).
- Each member of a link set holds a linear-memory slot of its own. The pool has
  65024 slots of 2 GiB (`src/kernel/include/arch/<arch>/vm_layout.h`).

### Implementation Order

1. Host-only spike: a library and a main module in C, and a fixed-layout main
   module in each other language; dump what the toolchains emit (Open
   Questions).
2. Loader core, host-testable: the `dylink.0` parser, the profile validator,
   the layout planner, the symbol resolver, the initialisation planner, the
   `DL` error domain.
3. Packaging: the library flag, `kind = "library"`, the `.wlp` build rule
   with per-architecture AOT and signing, staging to `/wasmos/system/lib`; the process
   manager collecting the link set; `pkg install` of a
   library into `/user/lib`.
4. WARP frontend and runtime (x86_64): imported memory, table and globals,
   base-relative segments, late-bound imports, canonical signatures, the
   shared table, the instantiation API.
5. WARP backends, x86_64 then aarch64: the memory-size cell, instance
   switching on indirect and direct calls, the trap path.
6. Kernel WARP integration: one address space per link set, shared commits,
   link-set-wide bookkeeping and teardown; a smoke test on both architectures,
   JIT and AOT.
7. The system libraries: `libc.wlp` (with the service runtime) and `libui.wlp`, built
   position-independent, replacing the per-language copies and substitutes
   in every language's SDK. They
   depend on the shared table (callbacks into the main module: `qsort`,
   coroutine resume functions, UI handlers) and on direct instance-switching
   calls (every libc call crosses a module boundary, `memcpy`, `memmove` and
   `memset` included, since the SDK compiles with `-fno-builtin`); inside the
   library each of those three is one `memory.copy` or `memory.fill`
   (`src/libc/src/mem.c`).
8. `dlopen`: the `dl_*` host calls and the libc functions.
9. Libraries beyond libc and libui, with consumers in each language:
   `libcbor.wlp` and `libvg.wlp` (#698), then mbedTLS as `libtls.wlp`
   (#835): the crypto API, then the TLS client; `libz.wlp` (#826),
   `libzstd.wlp` (#825), `libbz2.wlp` (#1164), `liblzma.wlp` (#1165) and
   `libcompress.wlp` (#1166); `libterm.wlp` (#834); `libvector.wlp`, the
   first library written in Rust (#1244), then `libvg` (#1302) and `libui`
   (#1303) drawing through it.
