## Runtime Hosting and WASMOS-APP Format

> **Documentation status: Mixed reference and proposal.** Package loading,
> wasm3/WARP hosting, AOT loading, and broker primitives are implemented;
> remaining broker and runtime expansion is future work.

This document describes how WASMOS loads, instantiates, and runs code: the
WASM runtime integration (wasm3 or WARP), the WASMOS-APP binary container
format, the `make_wasmos_app` packaging tool, and the language-shim ABI that
lets C, Rust, Go, Zig, and AssemblyScript programs share a single
kernel-facing entry point.

Two WASM runtime backends are available, selected by the Kconfig choice in a
build directory's `.config` (seeded from a defconfig, e.g.
`configs/x86_64_warp_smp_defconfig`):

| Backend             | Kconfig symbol                    | Character                                           |
|---------------------|-----------------------------------|-----------------------------------------------------|
| **WARP** (default)  | `WASMOS_WASM_RUNTIME_WARP=y`      | Single-pass JIT/AOT compiler (x86_64, aarch64); near-native speed; primary runtime |
| **wasm3**           | `WASMOS_WASM_RUNTIME_WASM3=y`     | Tree-walking interpreter; pure C; minimal footprint; compatibility tier |

Both backends implement the same `wasm_driver_t` API and pass `run-qemu-test`.
WARP is the default on every architecture and runs every integration battery.
wasm3 is a compatibility tier: it must boot and pass the core batteries (boot,
scheduler and IPC, filesystem, language runtimes; `compat_tier` in
`tests/batteries.json`); heavy workloads may degrade on it, preferably with a
logged message rather than a failure. Performance-sensitive features are
validated on WARP.

---

### wasm3 Runtime Integration

The kernel hosts wasm3 directly in
`src/kernel/wasm_driver.c` and `src/kernel/wasm3_shim.c`. There is no shared
runtime state between processes; every process that runs WASM gets its own
`IM3Environment`, `IM3Runtime`, and `IM3Module`.

#### Heap Model

The wasm3 heap allocator is a chunked bump allocator defined in
`wasm3_shim.c`. Key constants:

| Constant                   | Value    | Meaning                                   |
|----------------------------|----------|-------------------------------------------|
| `WASM3_HEAP_DEFAULT_PAGES` | 1024     | Default preferred chunk size (4 MB)       |
| `WASM3_HEAP_MIN_PAGES`     | 32       | Minimum chunk size (128 KB)               |
| `WASM3_HEAP_MAX_CHUNKS`    | 64       | Maximum number of heap chunks per process |
| `WASM3_HEAP_ALIGN`         | 16 bytes | Allocation alignment                      |
| `WASM3_HEAP_MAX_BYTES`     | 2 GB     | Hard cap on runtime heap per process      |

Each process has a `wasm3_heap_slot_t` identified by PID:

```c
typedef struct {
    uint32_t pid;
    size_t preferred_chunk_size;    /* set by wasm3_heap_configure() */
    size_t max_size;                /* 2 GB ceiling */
    size_t committed_size;          /* sum of allocated chunks */
    uint32_t chunk_count;
    wasm3_heap_chunk_t chunks[WASM3_HEAP_MAX_CHUNKS];
} wasm3_heap_slot_t;
```

The allocator grows by appending chunks. Each new allocation advances the
tail chunk offset; once the chunk is exhausted a new physical-memory chunk is
appended. Freeing and in-place `realloc` are only optimized for tail
allocations — non-tail frees are silently accepted but the memory is not
reclaimed until the whole runtime is torn down at process exit.

#### Preemption Guard

All wasm3 entry points (`wasm_driver_start`, `wasm_driver_call`,
`wasm_driver_call_entry`, and the VM-thread entry) enter the runtime lock before
touching runtime state. wasm3 is not thread-safe or re-entrant; the lock
serializes runtime execution across CPUs. Preemption guards remain paired in
the same call frame where required by the entry path (or are handled by
`wasm_driver_leave_runtime`).

#### PID Binding

The heap is keyed by PID, not context ID. Before a wasm3 operation the caller
calls `wasm3_heap_bind_pid(pid)` to pin the heap lookup to the owner process,
even when the call originates from a different kernel context. The previous PID
is saved and restored via `wasm3_heap_restore_pid(previous_pid)`. This allows
the process manager (running as its own process) to start a new driver's
runtime under the driver's PID.

#### VM Thread Support

For drivers and services that need to spawn additional WASM execution contexts,
`wasm_driver_spawn_vm_thread()` allocates a `wasm_driver_thread_slot_t` from a
fixed table of 64 slots (`WASM_DRIVER_THREAD_SLOTS=64`) and spawns a kernel
worker thread. Each VM thread creates a fresh `IM3Environment`/`IM3Runtime`/
`IM3Module` stack, links the WASMOS host imports, and calls the requested
export with up to 4 `uint32_t` arguments. The slot is freed when the thread
exits.

#### Startup Sequence

`wasm_driver_start()` follows this order:

1. `wasm3_heap_configure()` — registers the PID/heap slot with size hints from
   the WASMOS-APP manifest (`stack_pages_hint * 4096`, `heap_pages_hint * 4096`;
   64 KB default when hints are zero).
2. `preempt_disable()` + `wasm3_heap_bind_pid()`.
3. `m3_NewEnvironment()` → `m3_NewRuntime(env, stack_size, NULL)` → `m3_ParseModule()` → `m3_LoadModule()`.
4. `wasm3_link_wasmos(module)` and `wasm3_link_env(module)` — bind all WASMOS
   host imports and WASI-compatible env imports.
5. `ipc_endpoint_create()` — allocate the driver's IPC endpoint.
6. Mark driver active, register in `g_wasm_driver_registry`.
7. `preempt_enable()`.

On teardown, `wasm_driver_stop()` calls `m3_FreeRuntime()`, `m3_FreeEnvironment()`,
unregisters from the registry, and resets the driver struct.

---

### WASMOS-APP Container Format

The WASMOS-APP file (`.wap`) is the deployment unit. Every driver, service, and
application is packed into this format by `make_wasmos_app`.

#### Format Version

The parser in `wasmos_app.c` accepts exactly one version, `WASMOS_APP_VERSION`
(currently **14**), with exactly one `header_size`. Every package is repacked from
source on each build, so an older container is rejected, never reinterpreted:
v10 reuses v9's header size and changes what one count means, which only the
version tells apart. Out-of-tree packages have to be repacked after a bump.

| Version      | Change                                                                  |
|--------------|-------------------------------------------------------------------------|
| 9            | Register-window (`[[regions]]`) table; driver-match table removed       |
| 10           | Dependency table (`[deps]`) replaces the required-endpoint table        |
| 11           | `signature_size`: an optional Ed25519 signature ends the package        |
| 12           | AOT table: `compiled_count` binaries, each tagged with its ELF machine  |
| 13           | Each AOT record names the host-call table it was compiled against       |
| 14 (current) | Asset table (app manifest, icons) after the mem hints; `WANTS_GUI` flag |

#### Header Layout

```c
typedef struct __attribute__((packed)) {
    char     magic[8];          /* "WASMOSAP", not NUL-terminated */
    uint16_t version;           /* WASMOS_APP_VERSION */
    uint16_t header_size;       /* sizeof(this struct) */
    uint32_t flags;             /* WASMOS_APP_FLAG_* bitmask */
    uint32_t name_len;
    uint32_t entry_len;
    uint32_t wasm_size;         /* raw payload size in bytes */
    uint32_t dep_count;         /* up to WASMOS_APP_MAX_DEPS (16) */
    uint32_t cap_count;         /* up to 8 */
    uint32_t mem_hint_count;    /* always 2: stack + heap */
    uint32_t compiled_count;    /* WARP AOT binaries, up to WASMOS_APP_MAX_COMPILED (4) */
    char     subsystem_tag[8];  /* ASCII, NUL-padded runtime tag */
    uint32_t region_count;      /* up to WASMOS_APP_MAX_REGIONS (4) */
    uint32_t signature_size;    /* 0 (unsigned), else the signature record's length */
    uint32_t asset_count;       /* up to WASMOS_APP_MAX_ASSETS (32); 0 = no assets */
    uint32_t asset_offset;      /* absolute offset of the asset table, 0 without one */
    uint32_t asset_size;        /* bytes the asset records fill, at most 1 MiB */
} wasmos_app_header_t;
```

The layout -- this header, every record, the flags and the bounds -- has one
definition, `src/drivers/include/wasmos_wap_format.h`, which depends on
`<stdint.h>` only. The packer, the kernel parser, the exec-format probe, the
libsys reader (`wasmos/wap_meta.h`), the host tests and the SDK all include it;
none keeps a copy.

#### Payload Layout (after header)

The parser walks the blob in this fixed order, same as the packer writes it:

```
[header]
[name bytes]
[entry export bytes]
[dep_count × (wasmos_app_dep_record_t + name bytes)]
[cap_count × (wasmos_cap_request_t + name bytes)]
[region_count × wasmos_app_region_t]
[mem_hint_count × wasmos_mem_hint_t]
[asset_count × (wasmos_app_asset_record_t + name bytes + data bytes)]
[raw WASM or ELF bytes]
[compiled_count × {u16 e_machine, u16 reserved, u32 size, u32 hostcall_abi}]
[the compiled_count WARP AOT binaries, in table order]
[Ed25519 signature if signature_size > 0]
```

#### AOT Binaries

A package carries one WARP AOT binary per architecture it was compiled for,
each tagged with the ELF `e_machine` of its code (`EM_X86_64` 62,
`EM_AARCH64` 183). WARP records no ISA in a compiled binary, so the tag is
what keeps a binary for one architecture from executing on another.
`wasmos_app_parse` refuses a zero tag, a zero size and a tag listed twice.

An AOT binary runs as native code and skips every check WARP's compiler emits
for the bytecode (bounds checks included), so it is trusted like a native
image: `wasmos_app_aot_select` hands it to the runtime only when the package is
signed by a trusted key -- the system key or a publisher's
([Capability and Policy](10-capability-and-policy.md), "Signed Packages") --
whatever capabilities it asks for, and then only the binary tagged
`ARCH_ELF_MACHINE`. Otherwise the package starts from its bytecode and the
WARP driver logs why: `no AOT binary for this architecture, compiling <name>
at load`, or `AOT binary of a package not signed by a trusted key, compiling
<name> at load`. A WASM package therefore runs on every architecture, and AOT
only changes how fast it starts. The module's name never opens a kernel log
line: console output is test input, and a utility's own errors start with
`<name>:`.

The `aot` key of the manifest's `[package]` table chooses what is packed:
`aot = true` the tree's own architecture, which is all a system driver,
service or utility needs since it ships with the kernel that runs it;
`aot = "all"` every architecture, a "fat" package for apps that travel between
systems (the `examples/` demo apps). The build refuses an `aot` key outside
`[package]` instead of reading it as "no AOT code".
A WARP tree builds one `warp_aot-<arch>` tool per target architecture and
only the ones its packages use.

An AOT binary rebinds its imports by POSITION in the host-call table
(`wasmos_symbols_aot.inc`), so each record also names the table it was compiled
against: `hostcall_abi` is `WASMOS_HOSTCALL_ABI_TAG`, a 32-bit FNV-1a hash
`scripts/gen_abi_hostcalls.py` derives from every entry's module, name and stub
signature in id order (`abi/generated/c/wasmos_hostcall_ids.h`). `warp_aot`
writes the tag of the table it compiled against beside each binary
(`<binary>.warpbin.abi`), and `make_wasmos_app` copies it into the record --
it refuses a `--compiled` binary without one -- so a binary keeps its
compiler's table wherever it is packed. The parser refuses a record with tag 0. A binary whose tag
is not the kernel's runs from its bytecode instead (`WASMOS_APP_AOT_STALE_ABI`;
the WARP driver logs `AOT binary compiled against another host-call table,
compiling <name> at load`), so adding, removing or re-signaturing a host call
costs an out-of-tree package its AOT start-up speed, never correctness.

#### Host-Call Imports

A package whose bytecode imports a function its runtime does not provide is
refused at spawn admission, after the signature check and before a process
exists (`wasmos_app_check_imports`). Both runtimes would otherwise leave such an
import unlinked and start the guest, which traps only when it reaches the call.
The check walks the module's import section (`wasm_imports_find_unknown`,
`src/kernel/wasm_imports.c`; table, memory and global imports are skipped) and
asks the runtime the package resolves to through its subsystem's `import_known`
hook, answered from the table that runtime links (WARP: the ring-3 symbol table;
wasm3: its generated link table plus its `env` links), so a package is judged
against exactly what would run it. The spawner is answered
`proc_spawn.UNKNOWN_HOSTCALL` and the kernel logs the first unknown import:
`[wasmos-app] refused, imports a host call this kernel does not provide
(<module>.<name>): <package>` -- the names are the guest's bytes, printed with
anything outside printable ASCII replaced and cut to a fixed length. A native
image and a broker subsystem have no hook and are not checked; an import section
that does not parse is left to the runtime, which refuses the module itself.

Variable-length sections are bounds-checked with 32-bit overflow-safe
arithmetic before any pointer access.

#### Signature

A signed package ends in a signature record, and nothing may follow it; the
header's `signature_size` is the record's whole length (0 for an unsigned
package):

```
u16  algorithm       1 = Ed25519 (RFC 8032), 2 = RSA-PSS with SHA-512
u16  signature length
u8   key id[16]      first 16 bytes of BLAKE2b-256 over the key's DER
                     SubjectPublicKeyInfo
     signature       over every byte before the record, header included
                     (RSA-PSS: over their SHA-512 digest)
```

The head is not signed: the algorithm and key id only say which key to check,
and naming the wrong ones makes verification fail. A record whose length
disagrees with `signature_size`, of an unknown algorithm, or of a length the
algorithm does not have, does not parse. Parsing only locates the record;
`wasmos_app_trust` looks the key id up among the keys the kernel trusts and
verifies against that key alone. What each trust level earns is the capability
policy's business ([Capability and Policy](10-capability-and-policy.md),
"Signed Packages"). `make_wasmos_app` signs with Ed25519 (`--sign <seed.hex>`)
or with RSASSA-PSS, SHA-512 for the hash and MGF1, salt as long as the digest
(`--sign-rsa <key.pem>`, a PEM RSA private key of 2048 to 4096 bits; its
signature length is the modulus length). The key id comes from the same
SubjectPublicKeyInfo that `make_wasmos_app --pubkey-pem` or `--rsa-pubkey-pem`
writes, so a key read from PEM and a package name it alike. The packer's RSA
support is an mbedTLS subset (`scripts/packer_mbedtls_config.h`); the kernel
verifies with its own (`src/kernel/crypto/kernel_mbedtls_config.h`), which
accepts a salt of any length.

#### Flag Bits

| Flag                                | Value    | Meaning                                                        |
|-------------------------------------|----------|----------------------------------------------------------------|
| `WASMOS_APP_FLAG_DRIVER`            | `1 << 0` | Device driver; may hold hardware capabilities                  |
| `WASMOS_APP_FLAG_SERVICE`           | `1 << 1` | Kernel service; no hardware direct access                      |
| `WASMOS_APP_FLAG_APP`               | `1 << 2` | Unprivileged application                                       |
| `WASMOS_APP_FLAG_NEEDS_PRIV`        | `1 << 3` | Requests privileged spawn path                                 |
| `WASMOS_APP_FLAG_NATIVE`            | `1 << 4` | ELF payload; valid only with DRIVER or SERVICE                 |
| `WASMOS_APP_FLAG_STORAGE_BOOTSTRAP` | `1 << 5` | Must be initfs-resident; cannot be overridden by runtime rules |
| `WASMOS_APP_FLAG_WANTS_TTY`         | `1 << 6` | Wants a controlling TTY; PM fills `spawn_info.tty`             |
| `WASMOS_APP_FLAG_WANTS_GUI`         | `1 << 7` | Draws through the compositor; has no use for a terminal        |

`WASMOS_APP_FLAG_NATIVE` without `DRIVER` or `SERVICE` is a parse error.
`WANTS_TTY` and `WANTS_GUI` are independent requests of the spawner; both may
be set. `WANTS_GUI` is carried and readable from the header; no spawner acts on
it yet (TODO(#535): the process manager refuses a `WANTS_GUI` spawn while no
display provider is registered).

The rule that separates the header from the assets: what the kernel or the
process manager ENFORCES is a header field or flag; what only DESCRIBES the
package -- its display name, icon, document types -- is an asset, which the
kernel never interprets.

#### Asset Table

```c
typedef struct __attribute__((packed)) {
    uint16_t format;    /* WASMOS_APP_ASSET_FORMAT_*: CBOR=1, SVG=2, TVG=3; never 0 */
    uint16_t name_len;
    uint32_t size;
} wasmos_app_asset_record_t;  /* followed by name_len name bytes, then size data bytes */
```

An asset is a named blob the package carries for whoever presents it. The table
starts exactly where the mem hints end, and the header's `asset_offset` must
say so: the absolute offset is what lets a reader fetch header and table with
two reads and no walk. The parser checks the framing only -- the records fill
`asset_size` exactly, every format is non-zero, every name is 1..63 bytes of
`[A-Za-z0-9._-]` not starting with `.` and unique in the package -- and keeps a
pointer to the table in `wasmos_app_desc_t.assets`. It never reads an asset's
bytes, and accepts a format it does not know, so a new format needs no kernel
change. The signature covers the table like every other byte: an icon or a
display name changed after signing makes the package `INVALID`.

#### App Manifest

The asset `app.manifest` (format CBOR, at most 16 KiB) describes an app to the
desktop. The packer writes it from the linker manifest's `[app]` tables; a
package without `[app]` has no assets. Keys (text unless noted; `?` optional):

| Key            | Value                                                                        |
|----------------|------------------------------------------------------------------------------|
| `display_name` | the name shown to a user                                                     |
| `version`?     | the app's version                                                            |
| `category`?    | the start-menu group                                                         |
| `description`? | one line                                                                     |
| `icon`?        | the NAME of the icon asset (SVG or TinyVG)                                   |
| `documents`?   | array of maps: `name`, `extensions` (array of text, no dot), `role` (`editor` or `viewer`); the desktop opens such a file by starting the app with the file's absolute path as its one argument (doc 20, "Documents") |
| `launchers`?   | array of maps, one start-menu entry each: `args` (array of text), `name`?, `category`?, `icon`? |

A package without `launchers` is not listed in the start menu. The encoding is
a restricted, deterministic subset of RFC 8949, which the packer and every
reader enforce:

- items: maps with text keys, text (UTF-8), unsigned and negative integers,
  `false`/`true`, arrays -- no tags, floats, byte strings, `null`, undefined
  or other simple values;
- deterministic encoding (§4.2.1): every head in its shortest form, no
  indefinite lengths, map keys strictly ascending by encoded bytes (so none is
  repeated);
- nesting at most 8 deep.

CBOR is TinyCBOR (`libs/tinycbor`, a subtree, built without floating point
everywhere): the packer encodes with it and checks its own output with
TinyCBOR's canonical-form validator; guests read through libsys's
`wasmos/wap_meta.h` (`wasmos_wap_read_header`, `wasmos_wap_asset_find`,
`wasmos_wap_manifest`, which also enforces the 16 KiB bound, and the
`wasmos_cbor_*` accessors), which validates with TinyCBOR -- built with its
recursion bounded to the subset's depth, so a deeply nested manifest is refused
before it can exhaust a guest's stack -- and refuses the item types its
validator lets through. A module
using it links `-ltinycbor`, which the SDK ships with `cbor.h`. Failures are
codes of the `package` error domain (`abi/errors.yaml`).

The kernel and the process manager never decode a manifest: the process
manager runs in ring 0, and a manifest may come from an unsigned package. It
hands a running process's assets on verbatim (`PROC_IPC_APP_ASSET`, doc 09,
"Package Assets"), and the reader decodes them.

#### Dependency Records

```c
typedef struct __attribute__((packed)) {
    uint8_t  strength;   /* WASMOS_APP_DEP_NEEDS=1, _WANTS=2, _PROVIDES=3 */
    uint8_t  kind;       /* WASMOS_APP_DEP_KIND_NAME=1, _CLASS=2 */
    uint16_t name_len;   /* 1..35 for a name, 1..15 for a class */
} wasmos_app_dep_record_t;  /* followed by name_len name bytes */
```

A record names a peer by service NAME or service CLASS, never by binary.
`needs` is a hard dependency (shutdown order and restart cascade belong to it,
and a cycle of `needs` edges fails the build), `wants` a soft one, `provides`
what the package registers itself. The table is data: the parser bounds-checks
it into `wasmos_app_desc_t.deps`, and nothing gates a start on it — a package
follows its peers at run time through service-name watches (see
[Process and IPC](09-process-and-ipc.md)). The build runs
`make_wasmos_app --check-deps` over every `linker.metadata` (target
`check-deps`, a dependency of the kernel), which fails on a `needs` cycle. An
edge runs to every OTHER unit providing the name or class, so a unit that both
provides and needs a class (a partition driver over disks) has no self-edge.

#### Memory Hints

Two fixed hint records are always written (kind=STACK, kind=HEAP):

```c
typedef struct __attribute__((packed)) {
    uint32_t kind;        /* WASMOS_APP_MEM_HINT_STACK=1, _HEAP=2 */
    uint32_t min_pages;   /* 4096 bytes per page */
    uint32_t max_pages;   /* reserved; parsed but not enforced */
} wasmos_mem_hint_t;
```

The kernel converts page counts to byte sizes: `pages * 4096`. A zero
`min_pages` for stack or heap causes the runtime to fall back to 64 KB.

#### Startup Contract (spawn-info)

Startup values are **no longer** passed through entry-arg registers. At spawn
time the process manager builds one `wasmos_spawn_info_t`
(`src/drivers/include/wasmos_spawn_info.h`) — a versioned header followed by the
argv blob — into a child-owned transfer buffer and records its `buffer_id` on
the process. The child retrieves it by execution model:

- **WASM** processes call the `wasmos_spawn_info_buffer()` hostcall to get the
  `buffer_id` (0 if none), then read the header + args with `xfer_buffer_read`.
- **Native** drivers/services call `api->spawn_info(&hdr, args_buf, args_cap)`
  (native ABI v7), which fills the header and copies the args directly.

The header carries `proc_endpoint`, `tty`, `module_count`, `module_index`, and
the argv offset/length; it is versioned (`magic`/`version`/`header_size`) so new
fields append without breaking older binaries. Service endpoints are **not**
carried here — a child resolves them with `svc_lookup` (e.g. `fs-fat` looks up
`"block"`). TTY allocation is requested with the `wants_tty` manifest key
(`WASMOS_APP_FLAG_WANTS_TTY`), which makes PM allocate a TTY and fill
`spawn_info.tty`.

The libc shims expose the header through `wasmos_startup_proc_endpoint()`,
`wasmos_startup_tty()`, `wasmos_startup_module_count()`,
`wasmos_startup_module_index()`, and `wasmos_startup_args()` (C; equivalent
`startup.*` accessors in Zig/AssemblyScript). `wasmos_startup_arg(0)` remains as
a compatibility alias for `proc.endpoint`.

#### Capability Names (fail-closed at pack time)

`make_wasmos_app` validates capability names against a static allowlist: every
name `capability_kind_from_name` knows (`io.port`, `irq.route`, `mmio.map`,
`dma.buffer`, `system.control`, `subsystem.register`, `svc.class`,
`console.owner`, `spawn.grant`, `svc.control`, `pci.config`, `rtc.efi`,
`inventory.device`, `inventory.storage`), plus `ipc.basic`.

Any other name is a pack error. Capability correctness is enforced at build
time, not discovered at runtime.

---

### make_wasmos_app Packaging Tool

The tool in `scripts/make_wasmos_app.c` has two invocation modes:

**Manifest mode (preferred):**
```
make_wasmos_app --manifest <path> --in <module.wasm|elf> --out <module.wap>
                [--compiled <arch>=<module.warpbin>]... [--sign <seed.hex>]
```

Each `--compiled` binary needs the `.abi` sidecar `warp_aot` writes beside it
(its host-call table tag, "AOT Binaries" above); `--hostcall-abi <tag>` replaces
that tag in every record, a test fixture for a stale package.

`--sign` signs the package with the Ed25519 key a hex seed file (32 bytes)
names. The build signs every package it packs with its seed
(`WASMOS_SIGNING_KEY` in Kconfig; without one, a development seed created once
as `<build dir>/signing/dev-seed.hex`), and `make_wasmos_app --pubkey-c
<seed.hex> <out.c>` writes the matching public key as the C definition the
kernel compiles in. A kernel built with one key refuses privilege to packages
signed with another.

The manifest is a TOML-like file parsed from a `linker.metadata` file
colocated with each component's source directory. Sections:

```toml
version = 1

[package]
name     = "ata"
entry    = "initialize"
kind     = "driver"        # "driver" | "service" | "app"
subsystem = "WASM"         # optional; defaults to WASM or NATIVE
native   = false           # true for ELF native payloads
storage_bootstrap = true   # sets FLAG_STORAGE_BOOTSTRAP
wants_tty = false          # sets FLAG_WANTS_TTY
wants_gui = false          # sets FLAG_WANTS_GUI

[resources]
stack_pages = 16
heap_pages  = 16

[deps]                     # optional; names or "class:<name>", never binaries
needs    = ["devmgr.inv"]  # hard: shutdown order, restart cascade, cycle check
wants    = []              # soft: used when present
provides = ["class:block"] # what this package registers

[[capabilities]]           # zero or more; each is a separate table
name  = "io.port"
flags = 0

[[regions]]                # zero or more register windows, in the order the
kind  = "io"               # driver addresses them; position IS the region index
first = 0x01F0
last  = 0x03F7

[[regions]]
kind  = "bar"              # a BAR of the device the driver is bound to
index = 4
```

An app adds its app manifest ("App Manifest" above); every key below is
checked at pack time, and an unknown key, a missing `display_name`, a bad
`role` or extension, or an icon that is not a readable `.svg`/`.tvg` fails the
build. An SVG icon must also be one libui can draw (doc 20, "Vector icons"):
nanosvg must parse it into an image with a size and at least one shape, and it
may use only the elements nanosvg draws (`svg`, as the root only, `g`, `defs`,
`path`, `rect`, `circle`, `ellipse`, `line`, `polyline`, `polygon`,
`linearGradient`, `radialGradient`, `stop`) or that draw nothing (`title`,
`desc`, `metadata`, and elements under the editor-metadata prefixes
`sodipodi`, `inkscape`, `rdf`, `cc`, `dc` and `sketch`); `<text>`, `<use>`,
`<style>`, a nested `<svg>`, any other prefixed element and the like fail the
build rather than draw partly or blank. An SVG icon that TinyVG draws the
same as nanosvg does is packed as TinyVG (`src/shared/tinyvg`, specification
revision 1.0): the asset is named with the `.tvg` extension in place of
`.svg`, has format TVG, and the manifest's `icon` names it; an icon TinyVG
cannot draw the same (a dashed stroke, more than two gradient stops, a corner
without a round join, a non-zero fill that differs from even-odd, among the
refusals `tinyvg.h` lists) stays SVG. A `.tvg` icon must be a document the
TinyVG decoder accepts and that draws something. Two icons that pack under
one asset name fail the build.
`make_wasmos_app --svg2tvg <in.svg> <out.tvg>` converts one icon the same way
and fails, naming the construct, when it cannot; a module that compiles an
icon in rather than packing it converts it through it at build time
(`svg_to_tvg` in `scripts/buildgen/wasmos_rules.py`).
`make_wasmos_app --print-app-manifest <manifest> <out.cbor>` writes the
CBOR alone.

```toml
[app]
display_name = "Text Editor"
version      = "0.3.0"
category     = "Utilities"
description  = "Edit plain text files"
icon         = "icons/edit.svg"   # relative to linker.metadata; packed as asset "edit.tvg"

[[app.document]]                  # zero or more
name       = "Plain text"
extensions = ["txt", "md"]
role       = "editor"             # editor | viewer (default viewer)

[[app.launcher]]                  # zero or more start-menu entries
args = []
name = "New Window"               # optional overrides: name, category, icon
```

A `"bar"` region is resolved by device-manager against the device the driver is
bound to, and becomes a grant of the BAR's own kind: an I/O BAR an I/O-port
window, a memory BAR a memory-mapped window (which also needs the `mmio.map`
capability, and must start and end on a page boundary). A region the device
cannot supply refuses the spawn for that device, since skipping it would
renumber every region after it. The driver addresses both kinds the same way,
through the `io_region_*` host calls (doc 10, Register Windows).

A manifest declares what a package needs, never which device it is given. Device
binding is expressed in the device-manager rules
(`scripts/{initfs,system}/devmgr/rules/`), so it lives in one place and changes
without repacking the driver.

Subsystem tags are uppercase ASCII, at most 8 bytes, and are part of the
package ABI. Current in-tree tags:

- `WASM` — generic alias resolved to the kernel's built-in WASM backend
- `WASM3` — require the wasm3 backend
- `WARP` — require the WARP backend
- `WARP+JIT` — accepted as an alias for `WARP`
- `NATIVE` — native ELF payload

**Legacy positional mode:** still accepted for backward compatibility but not
used by the build system.

**Build targets:**
- `ninja -C out/<dir> make_wasmos_app` builds the packer (root `BUILD.py`)
- Each component's `BUILD.py` packs its module through `guest()` / `pack()` /
  `native()` in `scripts/buildgen/wasmos_rules.py`, which run
  `make_wasmos_app --manifest <linker.metadata> --in <image>` as a build edge
  to produce the `.wap` artifact; under WARP a module whose manifest says
  `aot = true` (or `"all"`) is compiled by `warp_aot-<arch>` first and bundled
  with its `.warpbin`s, tagged by architecture ("AOT Binaries" above);
  `warp_aot-<arch>` is a host tool built with one architecture's code
  generator (`JIT_TARGETS` in `src/tools/warp_aot/BUILD.py`), whatever the
  host's

---

### Language ABI

The kernel's entry convention for WASM processes is a single export:

```
wasmos_main() -> i32
```

Each language shim exports `wasmos_main` and translates it into the language's
native call convention. The export takes **no parameters**: the entry-arg
convention is retired, and the process manager calls every entry with an
argument count of zero (`pm_app_entry` in
`src/kernel/process_manager_spawn.c`). The arity is binding, not cosmetic —
wasm3 validates a call against the declared signature and refuses a mismatch
with `argument count mismatch`, killing the process at spawn, whereas WARP
calls whatever it is handed without checking. A parameterised entry therefore
fails under one backend and not the other. Applications read their startup
values from the spawn-info buffer via the `wasmos_startup_*()` accessors (see
*Startup Contract (spawn-info)* above).

| Language                                          | Export mechanism                              | Native entry called  |
|---------------------------------------------------|-----------------------------------------------|----------------------|
| C (`libc/src/startup.c`)                          | `WASMOS_WASM_EXPORT int32_t wasmos_main(void)` | `main(0, argv)`      |
| Rust (`libc/rust/wasmos.rs`)                      | `pub extern "C" fn wasmos_main()`             | `crate::main(&[])`   |
| Go (`libc/go/wasmos.go`)                          | `//export wasmos_main` + `func wasmos_main()` | `Main(emptyArgs)`    |
| Zig (`libc/zig/wasmos.zig`)                       | `pub export fn wasmos_main() callconv(.c)`    | `root.main()`        |
| AssemblyScript (`libc/assemblyscript/runtime.ts`) | `export function wasmos_main()`               | `runMain(main, ...)` |

The `wasmos_startup_*()` accessors read from the process's spawn-info buffer
(lazily loaded on first use), so the application can retrieve its startup values
after `main` starts. The kernel ABI is stable; the language surface is what the
developer sees.

#### Driver and Service Entries

WASM drivers and services export `initialize` instead of `wasmos_main`, under
the same zero-parameter rule:

```
initialize() -> i32
```

Native ELF drivers use the ELF `e_entry` address pointing at:

```c
int initialize(wasmos_driver_api_t *api, int module_count, int arg2, int arg3);
```

The `wasmos_driver_api_t` pointer is set to the kernel's native driver
function table; it is the only way native code reaches kernel internals. The
trailing int arguments are always passed as zero (the entry-arg convention is
retired) — native drivers read their startup values via `api->spawn_info()`.

---

### Runtime Load Path

When the process manager receives a spawn request for a WASMOS-APP blob, the
sequence is:

1. `wasmos_app_parse(blob, blob_size, &desc)` — validate and parse the container.
2. `wasmos_app_resolve_subsystem(&desc, &info)` maps the package tag onto a
   registered subsystem handler. The lookup is keyed directly by the 8-byte
   subsystem tag and returns a uniform result shape: handler kind
   (`BUILTIN`/future `BROKER`), resolved runtime tag, startup gating flags,
   and either an in-kernel ops table or the future external broker identity.
   Legacy packages without a tag are routed through compatibility aliases
   first. The current kernel populates that registry explicitly during early
   boot through `wasmos_app_init_subsystems()` +
   `wasmos_subsystem_register(...)`, using the shared uint32-keyed hashmap as a
   hash index and re-checking full tags inside each collision bucket.
3. The policy hook set by `wasmos_app_set_policy_hooks()` grants declared
   capabilities (a callback into the process manager).
4. `wasmos_app_start(&instance, &desc, owner_context_id, init_argv, init_argc)`:
   - Uses the resolved subsystem handler returned by `wasmos_app_resolve_subsystem()`.
   - Calls `g_capability_granter` for each capability in `desc.caps`.
   - Translates memory hints to byte sizes (`pages * 4096`, 64 KB floor).
   - Dispatches through the subsystem's `start` handler.
5. `wasmos_app_call_entry(&instance)` — dispatches through the subsystem's
   `call_entry` handler using the common instance-owned entry metadata.
6. `wasmos_app_stop(&instance)` dispatches through the subsystem's `stop`
   handler.

For WASM-backed built-in subsystems, the `start` handler calls
`wasm_driver_start()` and the entry handler calls `wasm_driver_call_unlocked()`.
For the native built-in subsystem, `start` calls `native_driver_start()` and
caches the result so the common entry path can still run through the same
`call_entry` contract. In the current kernel this registry is still built-in
and in-kernel; broker-backed registrations can now be represented in the
registry/result model, but `wasmos_app_start()` still rejects them until the
first IPC-routed subsystem broker lands.
Lookup no longer self-populates built-ins on first use; subsystem resolution is
read-only after boot-time registration succeeds.

Parse errors, failed endpoint resolution, and failed capability grants all
abort before any runtime state is created.

#### Executable Format Handlers

The subsystem registry now has a second registration surface alongside the
8-byte `.wap` subsystem-tag lookup: **broker-owned executable format
handlers**.

This is the intended path for additional executable formats that should remain
outside the kernel's built-in `.wap` container logic:

- `.jar` files owned by a JVM subsystem
- `.lua` files owned by a Lua subsystem
- shebang (`#!`) text files owned by a generic scripting subsystem

The current kernel keeps `.wap` as the only built-in executable package format.
Additional formats are represented as registry entries that attach a matcher
tree to a broker-backed subsystem registration.

Each handler currently records:

- handler name
- owning subsystem tag
- copied broker identity (`broker_name`, `broker_endpoint`)
- explicit priority
- `max_probe_bytes` budget for initial-byte probing
- a small matcher-node tree

The matcher tree is intentionally cheap and PM-friendly:

- `PREFIX(bytes...)`
- `EXTENSION(".lua")`
- `FILENAME("script")`
- `AND(left, right)`
- `OR(left, right)`
- `NOT(child)`

The registry validates matcher trees up front:

- bounded node count (`WASMOS_EXEC_MATCH_MAX_NODES`)
- acyclic structure
- valid child indexes
- non-empty leaf values
- prefix lengths that fit inside the handler's declared `max_probe_bytes`

Lookup evaluates all registered handlers against a lightweight probe
(`path`/`filename` + initial bytes) and returns the best match
deterministically:

1. higher `priority` wins
2. if priorities tie, lexicographically smaller handler name wins
3. if still tied, lexicographically smaller subsystem tag wins

PM-facing classification now exists as a separate helper:

- valid `.wap` headers are recognized first as the built-in executable format
- only non-`.wap` inputs fall through to broker-owned handler matching
- the helper exposes a single probe-byte budget that covers both `.wap`
  recognition and broker matchers

PM now has the first broker handoff contract as well:

- PM writes a `wasmos_broker_spawn_plan_request_t` into the tail of its loaded
  xfer buffer
- the guest blob stays at offset 0 in that same caller-owned xfer buffer
- PM currently lends that buffer to the broker read-only and sends
  `PROC_BROKER_IPC_SPAWN_PLAN_REQ`
- the broker currently replies with `PROC_BROKER_IPC_SPAWN_PLAN_RESP` pointing
  at a `wasmos_broker_spawn_plan_response_t` inside the broker's own xfer
  buffer
- PM borrows the broker buffer read-only, validates the returned plan against
  the matched handler identity, and only accepts a built-in `.wap` host-path
  plan kind for the current contract shape
- for that accepted plan kind, PM then reloads the returned host path through
  the ordinary path-spawn `.wap` flow and uses the broker-supplied host
  argument list (`host_args`, each argument NUL-terminated) as the host
  workload's arguments, replacing the guest's

Architecturally, broker delegation should be understood in generic transfer-
buffer terms:

- request payloads are caller-owned transfer buffers lent to the broker with
  the required read access
- reply plans are transfer buffers lent to the broker with the required write
  access
- these are logically distinct borrows, even if an implementation chooses to
  optimize or stage them differently

The current PM/broker implementation still carries a narrower single-active-
borrow assumption in parts of the kernel path. That is an implementation
constraint under active correction, not the intended broker contract.

This is still a bounded delegation step. PM now classifies executable inputs,
validates a broker-owned spawn plan, and can execute the returned `.wap`
host-path plan through the existing built-in spawn machinery. More complex plan
kinds still remain future work.

The first real broker is `src/services/wasmos_script_broker`: it registers the
`WSCRIPT` subsystem plus a `PREFIX("#!")` executable handler and derives its
spawn plan from the guest file's `#!<interpreter>` line (data-driven, not a
hardcoded path). For the `wamos-script` interpreter it returns a `WAP_PATH` plan
that launches `src/services/wasmos_script` — a standalone executor that drives
the shared `wasmos_script` `.rc` engine (`src/libc/src/script.c`, the same one
the CLI embeds) over IPC — with the guest script path as argv. This replaces the
earlier hardcoded broker smoke fixture.

Broker/handler registration is now capability-gated and owner-scoped:

- `PROC_IPC_SUBSYSTEM_REGISTER_BROKER` and `PROC_IPC_EXEC_HANDLER_REGISTER`
  require the registering context to hold `CAP_SUBSYSTEM_REGISTER`
  (`subsystem.register` in the manifest); otherwise PM returns
  `PROC_PM_ERR_NOT_AUTHORIZED`.
- The registry records each entry's owner context and enforces per-owner and
  global caps on brokers and handlers.
- `wasmos_subsystem_registry_drop_owner()` runs from `process_reap`, so a broker
  that exits leaves no stale endpoint or matcher behind.

Runtime status: on wasm3 the delegated script runs end to end; on WARP ring-3 the
executor's first xfer-buffer read of the delegated argv is not yet coherent with
the module's user-VA view (see `docs/STATUS.md`).

#### Target Subsystem Delegation Model

The long-term direction is to make `NATIVE` the only kernel-built-in
user-space execution path. All other runtimes (`WASM3`, `WARP`, `JVM`, `LUA`,
`BEAM`, and similar environments) move out of the kernel and become native
ring-3 subsystem components.

That split is intentionally two-layered:

- **Subsystem broker**: parses a package format, validates it, applies
  subsystem-specific policy, and decides how the workload should be realised.
- **Execution engine**: the actual runtime host that executes the workload
  once PM has created the process.

For some formats the broker and engine may be the same native binary. For more
complex environments they are conceptually distinct even if the first
implementation combines them.

The preferred execution model is **one native host process per guest
workload**, not a multi-tenant runtime daemon. That keeps ring-3 isolation,
ownership, `wait`/`kill`, exit status, ready signaling, and accounting aligned
with the existing per-process model.

Even when a guest workload is realised through a native host binary, that host
is treated as the implementation detail of the child process rather than as a
second user-visible process. The logical process identity remains the guest
package:

- `ps` should show the guest app/service/driver name and resolved runtime tag
- parent/child relationships remain attached to the guest workload
- lifecycle operations (`wait`, `kill`, ready, exit status) target the guest
  identity, not the host binary filename

This means future PM delegation should be read as **"realise this child through
engine X"**, not as "spawn a separate helper next to the child".

Executable-format ownership should therefore be understood as a broker concern,
not a kernel runtime enum:

- `.wap` remains the built-in package/container path
- extra executable formats are broker-registered handlers
- PM should do only cheap matching plus spawn-plan validation/execution
- the owning broker must revalidate the full guest format before execution

---

### Filesystem Namespace

The bootstrap filesystem namespace used by the process manager and device manager:

| Path                        | Backend                                          |
|-----------------------------|--------------------------------------------------|
| `/`                         | Virtual root (no backing store)                  |
| `/boot`                     | `fs-fat` (active FAT partition endpoint)         |
| `/user`                     | Reserved for secondary FAT backend               |
| `/init/devmgr/rules`        | Device-manager rule root (initfs bootstrap)      |
| `/boot/system/devmgr/rules` | Device-manager rule root (runtime override, FAT) |

`fs-init` (`fs.init` endpoint) handles initfs listing. `fs-manager` routes
virtual-path requests to the appropriate backend endpoint. Bootstrap storage
drivers (`ata`, `fs-fat`) are always backed by initfs rules and cannot be
overridden by runtime FAT rules.

---

### Structural Invariants

1. **Parse before grant.** `wasmos_app_parse` runs to completion before any
   endpoint or capability action. A malformed container never partially grants
   resources.

2. **Capability names validated at pack time.** `make_wasmos_app` rejects
   unknown capability names. The kernel never sees a capability name it does
   not recognize.

3. **No shared runtime state.** Runtime instances are process-local. There is
   no global environment or cross-process module sharing regardless of backend.

4. **Preemption guarded around runtime calls.** Timer IRQs cannot interrupt
   wasm3 interpreter or WARP JIT state transitions.

5. **Native payloads require privilege.** `FLAG_NATIVE` without `FLAG_DRIVER`
   or `FLAG_SERVICE` is a parse error; the container is rejected before spawn.

---

### WARP JIT Runtime Integration

WARP (WebAssembly Resource-Efficient Processor, Apache-2.0 / BMW AG) is a
single-pass x86_64 JIT compiler that compiles WASM bytecode to native machine
code before first execution.  It is enabled with `-DWASMOS_WASM_RUNTIME_WARP=ON`
and lives in `libs/warp/` (git subtree).

#### Kernel porting layer

WARP is a C++14 hosted library.  The kernel provides a freestanding porting
layer in `src/kernel/warp/`:

| File                   | Purpose                                                                                                          |
|------------------------|------------------------------------------------------------------------------------------------------------------|
| `compat/`              | nearly 30 freestanding C++14 standard-library headers (type_traits, tuple, array, mutex, atomic, exception, …)         |
| `cxx_abi.cpp`          | Exception ABI: `__cxa_throw` longjmps to a per-thread `__builtin_setjmp` checkpoint — no Dwarf/SJLJ unwinder needed |
| `link.cpp`             | ~50 `wasmos.*` V1 host-call wrappers (IPC, xfer buffers, block DMA, initfs, I/O ports, ACPI, scheduler, …)       |
| `shim.cpp`             | Two-tier kernel allocator (slab ≤ 112 bytes, page allocator for larger blocks), `operator new/delete`            |
| `mem_utils_kernel.cpp` | `vb::MemUtils` + `ExecutableMemory` backed by `pfa_alloc_pages` — no `<iostream>` or pthreads                    |
| `linker_stubs.cpp`     | `malloc`, `free`, `memchr`, wasm3 symbol stubs, RTTI vtables; no other POSIX function is defined                 |

`src/kernel/warp_driver.cpp` implements the full `wasm_driver_t` API using
`vb::WasmModule` as the backing runtime.

#### Exception boundary

WARP throws C++ exceptions internally.  These are contained within the
`warp_driver` layer via a `__builtin_setjmp` checkpoint
(`include/warp_exception.h`). The checkpoint belongs to the calling thread, not
the CPU: a ring-0 WARP call can block in a host call and resume on another CPU,
and must land on its own checkpoint when WARP throws.

```c
warp_exception_checkpoint_t *ckpt = warp_exception_get_checkpoint();
ckpt->active = 1;
if (__builtin_setjmp(ckpt->jbuf)) {
    /* WARP threw — log and return error */
}
/* WARP API call */
ckpt->active = 0;
```

`__cxa_throw` checks `ckpt->active` and calls `__builtin_longjmp` if set.  No
exception ever propagates into C kernel code.

#### Concurrency

Several CPUs can be inside WARP at once: `warp_runtime_enter` takes no lock,
because a lock around a WARP call would be held across its blocking IPC waits.
State shared between modules carries its own synchronisation instead — the
allocation tracking table and ring-3 linear-memory publication
(`mem_utils_kernel.cpp`), the small-block pool and per-pid configuration
(`shim.cpp`), `std::mutex` (`compat/mutex`, a kernel spinlock) and the
function-local static guards (`cxa_guard.h`). One `WasmModule` is driven by one
thread at a time, under its driver's lock. `libs/warp` itself has not been
audited for shared mutable state (`FIXME(smp-warp)` at `warp_runtime_enter`).

#### Memory model

WARP's global allocator is backed by the two-tier slab + page-allocator.  JIT
output pages are allocated below 512 MB (the kernel's higher-half identity
mapping window) so they are accessible at `phys | 0xFFFFFFFF80000000` and are
already mapped RWX by the initial page tables.

#### Host-call convention

Host functions follow WARP's V1 import convention — `ReturnType fn(Args..., void *ctx)` — where `ctx` is the `WarpCallContext*` that carries the `vb::WasmModule` pointer and calling PID.  Memory pointer arguments are raw i32 WASM offsets translated via `ctx->module->getLinearMemoryRegion(offset, size)`.

#### Known gaps

- `wasmos.console_read` is implemented (`warp_console_read`), but the WARP input
  path is polling-only: there is no ring doorbell, so a reader must poll the
  serial-backed source (see `docs/STATUS.md`).
- A few refinement TODOs remain in `src/kernel/warp/link.cpp` (SMP sync, overlay
  auto-map growth, PAT attrs, `irq.configure` split); host-call coverage itself
  is broad.
- Multi-threaded WASM (`wasm_driver_spawn_vm_thread`) is not yet functional under WARP.
