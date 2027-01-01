## Runtime Hosting and WASMOS-APP Format

> **Documentation status: Mixed reference and proposal.** Package loading,
> WARP hosting, AOT loading, library packages, and the broker path for
> executable formats are implemented. "Target Subsystem Delegation Model" is a
> proposal, as is any broker plan kind other than `WAP_PATH`.

This document describes how WASMOS loads, instantiates, and runs code: the
WASM runtime integration (WARP), the WASMOS-APP binary container
format, the `make_wasmos_app` packaging tool, and the language-shim ABI that
lets C, Rust, Go, Zig, and AssemblyScript programs share a single
kernel-facing entry point.

WARP is the WASM runtime of every build: a single-pass JIT/AOT compiler for
x86_64 and aarch64 whose guests run in ring 3 ("WARP JIT Runtime Integration"
below). It implements the `wasm_driver_t` API and runs every integration
battery.

A WASM guest has one thread; there is no host call that creates another.
Concurrency inside a guest is cooperative
([Coroutines, Futures, and Promises](32-coroutines-futures-promises.md)).

---

### WASMOS-APP Container Format

The WASMOS-APP file (`.wap`) is the deployment unit. Every driver, service,
application, and library (`.wlp`) is packed into this format by `make_wasmos_app`.

#### Format Version

The packer writes `WASMOS_APP_VERSION` (currently **17**). The parser in
`wasmos_app.c` accepts the versions from `WASMOS_APP_VERSION_MIN` (**14**) to
`WASMOS_APP_VERSION`, each bound to exactly one `header_size`
(`wasmos_app_header_size`). Versions 14 and 15 share one 72-byte header, which
ends at `asset_size` and reads `native_abi` as 0; versions 16 and 17 share
one 76-byte header. A version 14 compiled record has no kind and is read as an
AOT binary; a record before version 17 is 12 bytes, ends at `hostcall_abi`
and reads `cpu_features` as 0 (`wasmos_app_compiled_record_size`). A container older than the minimum is rejected, never
reinterpreted: v10 reuses v9's header size and changes what one count means,
which only the version tells apart. Out-of-tree packages have to be repacked
after a bump that raises the minimum.

| Version      | Change                                                                  |
|--------------|-------------------------------------------------------------------------|
| 9            | Register-window (`[[regions]]`) table; driver-match table removed       |
| 10           | Dependency table (`[deps]`) replaces the required-endpoint table        |
| 11           | `signature_size`: an optional Ed25519 signature ends the package        |
| 12           | AOT table: `compiled_count` binaries, each tagged with its ELF machine  |
| 13           | Each AOT record names the host-call table it was compiled against       |
| 14           | Asset table (app manifest, icons) after the mem hints; `WANTS_GUI` flag |
| 15           | Compiled records carry a kind: AOT binary or native payload             |
| 16           | `native_abi`: the system-call table a native image was built against    |
| 17 (current) | Each compiled record names the CPU features its code requires           |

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
    uint32_t cap_count;         /* as many as the package's bytes hold */
    uint32_t mem_hint_count;    /* the packer writes 2: stack + heap */
    uint32_t compiled_count;    /* compiled records, up to WASMOS_APP_MAX_COMPILED (4) */
    char     subsystem_tag[8];  /* ASCII, NUL-padded runtime tag */
    uint32_t region_count;      /* up to WASMOS_APP_MAX_REGIONS (4) */
    uint32_t signature_size;    /* 0 (unsigned), else the signature record's length */
    uint32_t asset_count;       /* up to WASMOS_APP_MAX_ASSETS (32); 0 = no assets */
    uint32_t asset_offset;      /* absolute offset of the asset table, 0 without one */
    uint32_t asset_size;        /* bytes the asset records fill, at most 1 MiB */
    uint32_t native_abi;        /* v16: WASMOS_NATIVE_SYSCALL_ABI_TAG for a ring-3
                                 * native image, else 0 */
} wasmos_app_header_t;
```

The layout -- this header, every record, the flags and the bounds -- has one
definition, `src/drivers/include/wasmos_wap_format.h`, which depends on
`<stdint.h>` only. The packer, the kernel parser, the exec-format probe, the
package reader (`wasmos/wap_meta.h`, in libcbor), the host tests and the SDK all include it;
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
[compiled_count × {u16 e_machine, u16 kind, u32 size, u32 hostcall_abi,
                   u32 cpu_features}]
[the compiled_count binaries (AOT binaries, native payloads), in table order]
[Ed25519 signature if signature_size > 0]
```

Every count in the header is walked, in this order, so a count the parser
ignores still moves the offset past its records. The dependency, region,
compiled and asset tables have fixed capacities, and a count above one rejects
the package rather than truncating it. The capability table has none: it holds
`cap_count` records,
bounded only by the package's bytes, and `wasmos_app_parse` keeps a view of
the validated records (`wasmos_app_desc_t.cap_records`, read in order with
`wasmos_app_cap_next`) rather than a copy, so it owns no storage and a
descriptor is dropped like any other view of the blob. A `cap_count` the
remaining bytes cannot hold, or a record that runs past them, is
`WASMOS_ERR_PACKAGE_BAD_CAPS`. A parse failure is always a packed
`WASMOS_ERR_PACKAGE_*` code (`BAD_HEADER`, `BAD_CAPS`, `BAD_ASSETS`,
`BAD_SECTION`; `wasmos_app.h`), which the process manager reports to a
spawner as `proc_spawn.BAD_PACKAGE`. The dependency table is bounded by
`WASMOS_APP_MAX_DEPS` (16), the size of a watched spawn's reply table
(`SPAWN_WATCH_DEPS_MAX`; #1247).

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
A tree builds one `warp_aot-<arch>` tool per target architecture and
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

An AOT binary may also use optional instructions of its architecture, which a
CPU of that architecture need not implement, so each record names them:
`cpu_features` is a set of `WASMOS_APP_CPU_*` bits of the record's machine
(`wasmos_wap_format.h`), 0 for code every CPU of the architecture runs. The
one feature is `WASMOS_APP_CPU_AARCH64_LSE`, ARMv8.1's atomics
([Memory Management](06-memory-management.md), "WASM Atomics"). `warp_aot
--cpu-features lse|none` chooses what the code may use; WARP records in the
binary what the code it emitted does use, and `warp_aot` writes that set on
the second line of the `.abi` sidecar, which `make_wasmos_app` copies into
the record (a tag-only sidecar is the baseline). The signature covers the
record. A binary requiring a feature outside `wasm_driver_cpu_features()` --
what every CPU implements, masked by the Kconfig switch
`WASMOS_WARP_ARM64_LSE` -- runs from its bytecode
(`WASMOS_APP_AOT_CPU_FEATURES`; the WARP driver logs `AOT binary requires a
CPU feature this system does not offer, compiling <name> at load`), and the
JIT compiles it for the CPU it runs on. A bit this kernel does not know is a
feature it does not offer. The driver checks WARP's own record in the binary
as well and compiles at load when the package record understates it.

AOT targets the baseline: the build passes no `--cpu-features`, so a packaged
binary runs from AOT on every core, a Raspberry Pi 4's Cortex-A72 included.
`WASMOS_WARP_AOT_ARM64_LSE` (default `n`) compiles every aarch64 binary for
LSE, for a system whose cores all have it; a `pack()` call takes
`aot_cpu_features={"aarch64": "lse"}` for one package
(`/examples/probes/atomic_probe_lse.wap`, `tests/test_warp_lse_aot.py`). The AOT cache
keys on the flag (`scripts/warp_aot_cached.py`), so both forms of a module are
cached side by side.

#### Native Payloads

A library package (`.wlp`) may carry a native payload per architecture: a
compiled record of kind `WASMOS_APP_COMPILED_KIND_NATIVE` whose bytes are an
ELF64 `ET_DYN` image of the record's `e_machine`, and whose `hostcall_abi` is
`WASMOS_NLIB_ABI_VERSION` (`wasmos_native_lib.h`) rather than a host-call table
tag. The package's wasm module is the payload's facade
([Dynamic Libraries](41-dynamic-libraries.md), "Native-Backed Libraries").
`wasmos_app_parse` refuses a native record outside a library package or in a
package without a wasm module; it refuses, for every record, a zero machine,
size or ABI and a second record of the same kind and machine. The packer takes
a payload as `--native <arch>=<elf>` and validates it with the kernel's own
image parser (`native_lib_parse`, `src/kernel/native_lib.c`) before packing it.

A payload is native code, so it passes the gate an AOT binary passes:
`wasmos_app_native_select` returns it only from a package signed by a trusted
key, and only the record tagged `ARCH_ELF_MACHINE` built against this kernel's
`WASMOS_NLIB_ABI_VERSION`; otherwise it answers why (`ABSENT`, `UNTRUSTED`,
`OTHER_ARCH`, `STALE_ABI`). Unlike an AOT binary, a payload has no bytecode to
fall back to: a library whose facade imports from `wasmos:native` and has no
selectable payload is refused at admission (`dylink.NATIVE_ABSENT`), and a
payload that selects but does not validate as an image is refused with
`dylink.NATIVE_IMAGE`.

A NATIVE package (`subsystem_tag` `NATIVE`, its payload an ELF image rather
than a wasm module) runs where its header's `native_abi` says
(`wasmos_app_native_privilege`). The value
`WASMOS_NATIVE_SYSCALL_ABI_TAG` (`abi/generated/c/wasmos_syscall_ids.h`, a
hash of the system-call table of `abi/syscalls.yaml`) marks an image built for
ring 3 against that table. The value 0 marks an image the ring-0 loader runs;
such a package starts only when the system key signed it, and at any other
trust it is refused with `WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM`
([Capability and Policy](10-capability-and-policy.md), "Signed Packages").
Every other `native_abi` value is refused with
`WASMOS_ERR_DRIVER_ABI_MISMATCH`. A ring-3 image is a static `ET_EXEC` linked
at `MM_USER_IMAGE_BASE` (0x88_0000_0000) whose ELF entry is the
libsys_native start file's `_wasmos_native_start`
(`src/libsys/native/native_start.c`, `native_start_<arch>.S`); the manifest's
entry is bound to the start file's `wasmos_native_entry`. The build does all
of it with `native(..., ring3=True)` (`scripts/buildgen/wasmos_rules.py`),
which compiles the start file, links it first with
`-e _wasmos_native_start --defsym=wasmos_native_entry=<entry>
--image-base=0x8800000000`, and packs with `--native-abi ring3`; the image's
own objects are compiled with `NATIVE_RING3_CFLAGS` (`-fPIE`: the small code
model's absolute relocations do not reach above 4 GiB on x86_64). How the
kernel loads and enters it is
[Ring 3](11-ring3-isolation-and-separation.md), "Native Service Isolation".

#### Host-Call Imports

A package whose bytecode imports a function its runtime does not provide is
refused at spawn admission, after the signature check and before a process
exists (`wasmos_app_check_imports`). WARP would otherwise leave such an
import unlinked and start the guest, which traps only when it reaches the call.
The check walks the module's import section (`wasm_imports_find_unknown`,
`src/kernel/wasm_imports.c`; table, memory and global imports are skipped) and
asks the runtime the package resolves to through its subsystem's `import_known`
hook, answered from the table that runtime links (WARP: the ring-3 symbol
table), so a package is judged
against exactly what would run it. The spawner is answered
`proc_spawn.UNKNOWN_HOSTCALL` and the kernel logs the first unknown import:
`[wasmos-app] refused, imports a host call this kernel does not provide
(<module>.<name>): <package>` -- the names are the guest's bytes, printed with
anything outside printable ASCII replaced and cut to a fixed length. A native
image and a broker subsystem have no hook and are not checked; an import section
that does not parse is left to the runtime, which refuses the module itself.

WARP links its own `builtin` module before consulting any symbol table
(`Frontend::parseImportSection`, `libs/warp/src/core/compiler/frontend/Frontend.cpp`), so
WARP's hook (`wasm_driver_import_known`, `warp_driver.cpp`) accepts those
names too, from a list that must match WARP's `builtinFunctionNames`; a
builtin left out of it refuses every package that imports it. The check is by
name only: WARP also matches a builtin's signature, and an import with the
wrong one passes admission, stays unlinked and traps when called.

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

#### Signed Files

A file the build produces for the system to rely on, other than a package, is
a signed file (`src/drivers/include/wasmos_signed_file_format.h`):

```
u8   magic[8]        "WASMOSSF"
u16  version         1
u16  header_size     20
u32  kind            what the payload is: 1 = app catalog
u32  payload_size    at most WASMOS_SIGNED_FILE_MAX_PAYLOAD (16 MiB)
u32  signature_size  the signature record's length, 0 for an unsigned file
     payload
     signature record   as a package's ("Signature" above), over every byte
                        before it
```

The sizes add up to the file; nothing follows the record. The kernel verifies a
signed file with the keys it checks packages with (`wasmos_signed_file_verify`)
and hands the payload to a client only through `PROC_IPC_SIGNED_FILE_READ`
(doc 09, "Signed File Read"), which copies it out of the bytes it verified;
what a trust level earns is the reader's to decide.

**The app catalog** (kind 1) is the build's record of the packages it installs
in the app registry's search path, `/wasmos/system/apps.catalog` (doc 23, "App
Registry"). Its payload, all little-endian:

```
u32  version         1
u32  dir_count       at most 16
u32  entry_count     at most 4096
u32  reserved        0
dir_count x   { u16 length, bytes }     absolute, no trailing '/', sorted
entry_count x { u16 path_len, u16 reserved (0), u32 size, u32 trust,
                u8 key_id[16], u32 prefix_len,
                path_len bytes of path,  prefix_len bytes of prefix }
```

Each entry is a package directly in one of the directories, sorted by path,
each path once (at most 255 bytes): its size, the key id its signature record
names (zero for an unsigned package), its trust as the kernel judges it with
the keys the build installs (`APP_TRUST_SYSTEM`, `_PUBLISHER`, `_UNSIGNED` or
`_INVALID`; never `_ALLOWED`, which is the running system's allowlist), and its
prefix: its bytes from the start through the end of its asset table, at most 2
MiB, none for a package without assets. The registry's reader
(`src/services/appreg/appreg_catalog.c`) refuses anything else.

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
| `WASMOS_APP_FLAG_LIBRARY`           | `1 << 8` | Library package (`.wlp`): loaded into a link set, never spawned |

`DRIVER`, `SERVICE`, `APP`, and `LIBRARY` are the package kind, and exactly one is
set. A library has an empty entry, no capabilities and no regions, and sets none of
the flags `1 << 3` to `1 << 7` ([Dynamic Libraries](41-dynamic-libraries.md)).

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
TinyCBOR's canonical-form validator; guests read through
`wasmos/wap_meta.h` (`wasmos_wap_read_header`, `wasmos_wap_asset_find`,
`wasmos_wap_manifest`, which also enforces the 16 KiB bound, and the
`wasmos_cbor_*` accessors), which validates with TinyCBOR -- built with its
recursion bounded to the subset's depth, so a deeply nested manifest is refused
before it can exhaust a guest's stack -- and refuses the item types its
validator lets through. The reader ships in `libcbor.a` and `libcbor.wlp`
with the TinyCBOR it is built on: a module using it links `-lcbor`, or names
`libcbor.wlp`. Failures are
codes of the `package` error domain (`abi/errors.yaml`).

The kernel and the process manager never decode a manifest: the process
manager runs in ring 0, and a manifest may come from an unsigned package. It
keeps each process's package bytes for the process's whole life (a boot
module, or frames it owns until the reap) and hands a running process's assets
on verbatim (`PROC_IPC_APP_ASSET`, doc 09,
"Package Assets"), and the reader decodes them.

#### Capability and Region Records

```c
typedef struct __attribute__((packed)) {
    uint32_t name_len;
    uint32_t flags;      /* only dma.buffer reads it: a budget in 4 KiB pages */
} wasmos_cap_request_t;  /* followed by name_len name bytes */

typedef struct {
    uint8_t  kind;       /* WASMOS_APP_REGION_IO or WASMOS_APP_REGION_BAR */
    uint8_t  bar_index;  /* BAR only: 0..5 */
    uint16_t first;      /* IO only: inclusive port range, first <= last */
    uint16_t last;
} wasmos_app_region_t;
```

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

The packer always writes two hint records (kind=STACK, kind=HEAP). The parser skips
the other defined kinds, `LINEAR` (0), `IPC` (3), and `DEVICE` (4):

```c
typedef struct __attribute__((packed)) {
    uint32_t kind;        /* WASMOS_APP_MEM_HINT_STACK=1, _HEAP=2 */
    uint32_t min_pages;   /* 4096 bytes per page */
    uint32_t max_pages;   /* written as 0 and not read */
} wasmos_mem_hint_t;
```

The kernel converts page counts to byte sizes: `pages * 4096`. A zero
`min_pages` for stack or heap causes the runtime to fall back to 64 KB.

#### Startup Contract (spawn-info)

Startup values are not passed as entry arguments. At spawn
time the process manager builds one `wasmos_spawn_info_t`
(`src/drivers/include/wasmos_spawn_info.h`) — a versioned header followed by the
argument list — into a child-owned transfer buffer and records its `buffer_id` on
the process. The child retrieves it by execution model:

- **WASM** processes call the `wasmos_spawn_info_buffer()` hostcall to get the
  `buffer_id` (0 if none), then read the header + args with `xfer_buffer_read`.
- **Native** drivers/services call `api->spawn_info(&hdr, args_buf, args_cap)`,
  which fills the header and copies the args directly.

```c
#define WASMOS_SPAWN_INFO_MAGIC   0x57535049u
#define WASMOS_SPAWN_INFO_VERSION 1u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;    /* cursor to the argument list */
    uint32_t proc_endpoint;  /* process-manager endpoint */
    uint32_t tty;            /* controlling TTY, 0 if none */
    uint32_t module_count;   /* boot modules */
    uint32_t module_index;   /* this module's boot index, 0 if N/A */
    uint32_t args_off;
    uint32_t args_len;       /* every argument's NUL included */
} wasmos_spawn_info_t;
```

Each argument is followed by a NUL, exactly as the spawner sent it, so an argument
may hold spaces. New fields are appended, and a reader uses `header_size` rather
than `sizeof` to find the arguments. Service endpoints are **not**
carried here — a child resolves them with `svc_lookup` (e.g. `fs-fat` looks up
`"block"`). TTY allocation is requested with the `wants_tty` manifest key
(`WASMOS_APP_FLAG_WANTS_TTY`), which makes PM allocate a TTY and fill
`spawn_info.tty`.

The libc shims expose the header through `wasmos_startup_proc_endpoint()`,
`wasmos_startup_tty()`, `wasmos_startup_module_count()`,
`wasmos_startup_module_index()`, `wasmos_startup_args()`, and
`wasmos_startup_argv()` (C; equivalent
`startup.*` accessors in Zig/AssemblyScript). `wasmos_startup_arg(0)` remains as
a compatibility alias for `proc.endpoint`.

#### Capability Names (fail-closed at pack time)

`make_wasmos_app` validates capability names against a static allowlist: every
name `capability_kind_from_name` knows (`io.port`, `irq.route`, `mmio.map`,
`dma.buffer`, `system.control`, `subsystem.register`, `svc.class`,
`console.owner`, `spawn.grant`, `svc.control`, `pci.config`, `rtc.efi`,
`inventory.device`, `inventory.storage`, `keyring.register`, `keyring.admin`,
`fs.inspect`, `acpi.opregion`, `apps.install`, `sysfs.register`, `keymap.set`),
plus `ipc.basic`. A manifest declares as many `[[capabilities]]` tables as it
needs; the packer has no bound of its own.

Any other name is a pack error. The kernel refuses an unknown name as well, since a
package may come from another packer.

---

### make_wasmos_app Packaging Tool

The tool in `scripts/make_wasmos_app.c` has two invocation modes:

**Manifest mode (preferred):**
```
make_wasmos_app --manifest <path> --in <module.wasm|elf> --out <module.wap>
                [--compiled <arch>=<module.warpbin>]...
                [--sign <seed.hex> | --sign-rsa <key.pem>] [--hostcall-abi <tag>]
                [--native-abi ring3|<tag>]
```

Each `--compiled` binary needs the `.abi` sidecar `warp_aot` writes beside it
(its host-call table tag and, on a second line, the CPU features its code
requires, "AOT Binaries" above); `--hostcall-abi <tag>` replaces
that tag in every record, a test fixture for a stale package.
`--native-abi` stamps the header's `native_abi` of a native package (refused
for any other): `ring3` writes `WASMOS_NATIVE_SYSCALL_ABI_TAG`, a number writes
itself, a test fixture for an image built against another table.

`--sign` signs the package with the Ed25519 key a hex seed file (32 bytes)
names. The build signs every package it packs with its seed
(`WASMOS_SIGNING_KEY` in Kconfig; without one, a development seed created once
as `<build dir>/signing/dev-seed.hex`), and `make_wasmos_app --pubkey-c
<seed.hex> <out.c>` writes the matching public key as the C definition the
kernel compiles in. A kernel built with one key refuses privilege to packages
signed with another.

**Catalog mode** writes the build's app catalog ("Signed Files" above):
```
make_wasmos_app --catalog --sign <seed.hex> --out <file> [--key <key.pem>]...
                [--dir <abs dir>]... [--entry <abs path>=<file.wap>]...
```
Each entry's trust is decided as the kernel decides it with the system key the
seed gives and exactly the `--key` keys (Ed25519 or RSA public keys in PEM); an
entry that does not lie directly in a `--dir` is refused. Directories and
entries are sorted, so the same inputs give the same bytes; the catalog is
signed with the seed. The build runs it once over every package the ESP
installs in `apps/`, `examples/` and `system/utils/` with the keys it installs
in `system/keys/`, and stages the result at `system/apps.catalog`
(`scripts/system/BUILD.py`).

The manifest is a TOML-like file parsed from a `linker.metadata` file
colocated with each component's source directory. Sections:

```toml
version = 1

[package]
name     = "ata"
entry    = "initialize"
kind     = "driver"        # "driver" | "service" | "app" | "library"
subsystem = "WASM"         # optional; defaults to WASM or NATIVE
native   = false           # true for ELF native payloads
storage_bootstrap = true   # sets FLAG_STORAGE_BOOTSTRAP
wants_tty = false          # sets FLAG_WANTS_TTY
wants_gui = false          # sets FLAG_WANTS_GUI
aot      = true            # read by the build: true, or "all" ("AOT Binaries")

[resources]
stack_pages = 16
heap_pages  = 16

[deps]                     # optional; names or "class:<name>", never binaries
needs    = ["devmgr.inv"]  # hard: shutdown order, restart cascade, cycle check
wants    = []              # soft: used when present
provides = ["class:block"] # what this package registers

[link]                     # optional; read by the SDK drivers, not the packer
initial_memory = 65536     # link-time sizes in bytes (docs/toolchain.md)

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
- `WARP` — require the WARP backend
- `WARP+JIT` — accepted as an alias for `WARP`
- `NATIVE` — native ELF payload

**Positional mode:** accepted for callers without a manifest; the build system does
not use it. It writes no AOT binary, regions, or dependencies.

**Other modes:** `--check-deps`, `--set-needed` (writes `[libraries] needed` into a
module), `--svg2tvg`, `--print-app-manifest`, `--pubkey-c`, `--pubkey-pem`,
`--genkey-rsa`, and `--rsa-pubkey-pem`.

**Build targets:**
- `ninja -C out/<dir> make_wasmos_app` builds the packer (root `BUILD.py`)
- Each component's `BUILD.py` packs its module through `guest()` / `pack()` /
  `native()` in `scripts/buildgen/wasmos_rules.py`, which run
  `make_wasmos_app --manifest <linker.metadata> --in <image>` as a build edge
  to produce the `.wap` artifact; a module whose manifest says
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
native call convention. The export takes **no parameters**: the process
manager calls every entry with an
argument count of zero (`pm_app_entry` in
`src/kernel/process_manager_spawn.c`). Applications read their startup
values from the spawn-info buffer via the `wasmos_startup_*()` accessors (see
*Startup Contract (spawn-info)* above).

| Language                                          | Export mechanism                              | Native entry called  |
|---------------------------------------------------|-----------------------------------------------|----------------------|
| C (`libc/src/startup.c`)                          | `WASMOS_WASM_EXPORT int32_t wasmos_main(void)` | `main(argc, argv)`   |
| Rust (`libc/rust/wasmos.rs`)                      | `pub extern "C" fn wasmos_main()`             | `crate::main(&args)` |
| Go (`libc/go/wasmos.go`)                          | `//export wasmos_main` + `func wasmos_main()` | `Main(args)`         |
| Zig (`libc/zig/wasmos.zig`)                       | `pub fn wasmos_main() callconv(.c)`, `@export` | `root.main()`        |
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
int initialize(wasmos_driver_api_t *api);
```

(`native_driver_entry_fn_t`, `src/drivers/include/wasmos_native_driver.h`; a
native async service links libsys's `async_initialize`, same signature.) For an
image the ring-0 loader runs (`native_driver_start`,
`src/kernel/native_driver.c`), the `wasmos_driver_api_t` pointer is the kernel's
native driver function table; for a ring-3 image it is the table the start file
(`src/libsys/native/native_start.c`) builds in the image's own data, every entry
a system call. Either way it is the only way native code reaches the kernel.
`api` is the only argument: a native image reads every startup value — process
manager endpoint, tty, module count and index, argv — from
`api->spawn_info()`.

---

### Runtime Load Path

When the process manager receives a spawn request for a WASMOS-APP blob, the
sequence is:

Admission, before a process exists:

1. `wasmos_app_parse(blob, blob_size, &desc)` — validate and parse the container.
2. `wasmos_app_admit(&desc, &trust)` — decide the package's trust level and refuse a
   signed package that no trusted key verifies.
3. The declared capabilities are checked against the package's trust level and what
   the requester holds (`capability_manifest_name_check`).
4. `wasmos_app_check_imports(&desc)` — refuse an unknown host-call import; a link set
   is checked with `wasmos_app_check_link_set`.
5. `wasmos_app_resolve_subsystem(&desc, &info)` maps the package tag onto a
   registered handler and checks that the `NATIVE` flag matches the handler's
   payload kind. The result carries the handler kind (`BUILTIN` or `BROKER`), the
   resolved runtime tag, the gating flags, and either an in-kernel ops table or the
   broker's name and endpoint. The registry is a hashmap keyed by the FNV-1a hash of
   the tag; each bucket holds the entries that share a hash and compares full tags. The kernel registers `NATIVE`, `WASM`, and its own runtime's tag
   at boot (`wasmos_app_init_subsystems`). The process is then created parked.

In the child, before its first instruction (`pm_app_entry`):

6. The process manager builds the spawn-info buffer.
7. `wasmos_app_start(&instance, &desc, owner_context_id, requester_cap_mask, trust,
   init_argv, init_argc, libs, lib_count)`:
   - Calls `g_capability_granter`, installed by `wasmos_app_set_policy_hooks()`,
     for each record of the capability table (`wasmos_app_cap_next`).
   - Resolves the subsystem again and selects the AOT binary
     (`wasmos_app_aot_select`), for the module and for each library.
   - Translates memory hints to byte sizes (`pages * 4096`, 64 KB when zero).
   - Dispatches through the subsystem's `start` handler.
8. `wasmos_app_call_entry(&instance, &status)` — dispatches through the subsystem's
   `call_entry` handler. The value the entry returns is the process's exit status.
9. `wasmos_app_stop(&instance)` dispatches through the subsystem's `stop`
   handler.

For WASM-backed built-in subsystems, the `start` handler calls
`wasm_driver_start()` and the entry handler calls `wasm_driver_call_unlocked()`.
For the native built-in subsystem, `start` calls `native_driver_start()`, which runs
the entry, and `call_entry` returns the cached result. `wasmos_app_start()` refuses a
`.wap` whose tag resolves to a broker (`app_start.NO_SUBSYSTEM`); brokers serve
executable formats instead (below).

Parse errors, admission refusals, and failed capability grants all abort before any
runtime state is created.

#### Executable Format Handlers

The subsystem registry has a second registration surface beside the 8-byte `.wap`
subsystem-tag lookup: **broker-owned executable format handlers**. `.wap` is the only
executable format the kernel knows. Any other format (a `#!` script; a `.jar` or
`.lua` file, were there a broker for one) is a registry entry that attaches a matcher
tree to a broker-backed subsystem registration.

Each handler records:

- handler name
- owning subsystem tag
- copied broker identity (`broker_name`, `broker_endpoint`)
- explicit priority
- `max_probe_bytes` budget for initial-byte probing
- a small matcher-node tree
- the registering context, which owns the entry

The matcher tree is intentionally cheap and PM-friendly:

- `PREFIX(bytes...)`
- `EXTENSION(".lua")`
- `FILENAME("script")`
- `AND(left, right)`
- `OR(left, right)`
- `NOT(child)`

The registry validates matcher trees up front:

- bounded node count (`WASMOS_EXEC_MATCH_MAX_NODES`, 16)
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

The process manager classifies a file it reads through one helper:

- valid `.wap` headers are recognized first as the built-in executable format
- only non-`.wap` inputs fall through to broker-owned handler matching
- the helper exposes a single probe-byte budget that covers both `.wap`
  recognition and broker matchers

For a broker-owned format PM asks the broker for a spawn plan:

- PM owns one transfer buffer. The guest blob is at offset 0, a
  `wasmos_broker_spawn_plan_request_t` follows it, and the strings the request names
  (handler name, path, arguments) follow that.
- PM lends the buffer to the broker with one READ and WRITE borrow and sends
  `PROC_BROKER_IPC_SPAWN_PLAN_REQ` (0x223) with `arg0` = request offset, `arg1` =
  size of the request and its strings, `arg2` = buffer id.
- The broker writes a `wasmos_broker_spawn_plan_response_t` into the same buffer and
  replies `PROC_BROKER_IPC_SPAWN_PLAN_RESP` (0x2A3) with `arg0` = its offset and
  `arg1` = its size, or `PROC_BROKER_IPC_SPAWN_PLAN_ERROR` (0x2E3).
- PM validates the plan against the handler it matched, revokes the borrow, and
  accepts one plan kind, `WASMOS_BROKER_PLAN_KIND_WAP_PATH`.
- PM reads the returned host path through the ordinary path spawn. The plan's host
  argument list (each argument NUL-terminated) replaces the guest's arguments.

```c
typedef struct __attribute__((packed)) {
    uint32_t version;              /* WASMOS_BROKER_SPAWN_PLAN_VERSION (1) */
    uint32_t spawn_flags;
    uint32_t blob_offset;          /* 0 */
    uint32_t blob_size;
    uint32_t path_offset, path_len;
    uint32_t args_offset, args_len;
    uint32_t handler_name_offset, handler_name_len;
    char     request_tag[9], runtime_tag[9], broker_name[9];
} wasmos_broker_spawn_plan_request_t;

typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t plan_kind;            /* NONE = 0, WAP_PATH = 1 */
    uint32_t plan_flags;
    uint32_t host_path_offset, host_path_len;
    uint32_t host_args_offset, host_args_len;
    char     request_tag[9], runtime_tag[9];
} wasmos_broker_spawn_plan_response_t;
```

Offsets are relative to the buffer, and string lengths exclude a NUL. PM waits
synchronously for the broker's reply (TODO in `pm_path_job_start_broker`).

A plan's tags must equal the broker's registration. PM keeps the registered
`runtime_tag` on the path job (`pm_path_job_t.broker_runtime_tag`) and reads the
host `.wap` the plan names; the child it spawns from that package carries two
tags (`process_t`, [Threading and Lifecycle](08-threading-and-lifecycle.md)):

- `runtime_tag`, the subsystem it belongs to: the broker's registered
  `runtime_tag` (`WSCRIPT`). `ps` and `/sys/proc/<pid>/runtime` report it.
- `host_tag`, the execution environment that runs it: the host package's own
  subsystem tag (`WARP`). `/sys/proc/<pid>/host` reports it, and the
  dispatcher's linear-memory resync keys on it.

A package spawned as itself carries its subsystem tag in both
([sysfs](40-sysfs.md), "Layout").

The one broker in the tree is `src/services/wasmos_script_broker`: it registers the
`WSCRIPT` subsystem plus a `PREFIX("#!")` executable handler and derives its
spawn plan from the guest file's `#!<interpreter>` line (data-driven, not a
hardcoded path). For the `wamos-script` interpreter it returns a `WAP_PATH` plan
that launches `src/services/wasmos_script` — a standalone executor that drives
the shared `wasmos_script` `.rc` engine (`src/libc/src/script.c`, the same one
the CLI embeds) over IPC — with the guest script path as argv.

Broker and handler registration is capability-gated and owner-scoped:

- `PROC_IPC_SUBSYSTEM_REGISTER_BROKER` and `PROC_IPC_EXEC_HANDLER_REGISTER`
  require the registering context to hold `CAP_SUBSYSTEM_REGISTER`
  (`subsystem.register` in the manifest); otherwise PM returns
  `WASMOS_ERR_PROC_PM_NOT_AUTHORIZED`.
- The registry records each entry's owner context and enforces per-owner and
  global caps: 8 brokers (4 per owner) and 16 handlers (8 per owner).
- `wasmos_subsystem_registry_drop_owner()` runs from `process_reap`, so a broker
  that exits leaves no stale endpoint or matcher behind.

#### Target Subsystem Delegation Model

This section is a proposal.

The long-term direction is to make `NATIVE` the only kernel-built-in
user-space execution path. All other runtimes (`WARP`, `JVM`, `LUA`,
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
| `/user`                     | FAT volume a device-manager rule selects by uuid |
| `/init/devmgr/rules`        | Device-manager rule root (initfs bootstrap)      |
| `/wasmos/system/devmgr/rules` | Device-manager rule root (runtime override, FAT) |

`fs-init` serves the initfs: it registers the service name `initfs.rules` and the
class `fs.backend`. `fs-manager` routes
virtual-path requests to the appropriate backend endpoint. Bootstrap storage
drivers (`ata`, `fs-fat`) are always backed by initfs rules and cannot be
overridden by runtime FAT rules.

---

### Structural Invariants

1. **Parse before grant.** `wasmos_app_parse` runs to completion before any
   endpoint or capability action. A malformed container never partially grants
   resources.

2. **Capability names validated at pack time.** `make_wasmos_app` rejects
   unknown capability names, and the kernel refuses a package that declares one.

3. **No shared runtime state.** Runtime instances are process-local. There is
   no global environment or cross-process module sharing. The
   modules of one process's link set share one linear memory and table.

4. **A runtime region does not hold preemption.** WARP guest code in ring 3 is
   preemptible, and WARP keeps its state per process or thread; the per-CPU heap
   binding is saved with a thread that yields and restored where it resumes.

5. **Native payloads require privilege.** `WASMOS_APP_FLAG_NATIVE` without
   `WASMOS_APP_FLAG_DRIVER` or `WASMOS_APP_FLAG_SERVICE` is a parse error; the
   container is rejected before spawn. A native image for the ring-0 loader
   (`native_abi` 0) is admitted only at system trust; at any other trust
   admission and start refuse it with `WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM`.

---

### WARP JIT Runtime Integration

WARP (WebAssembly Resource-Efficient Processor, Apache-2.0 / BMW AG) is a
single-pass compiler for x86_64 and aarch64 that compiles WASM bytecode to native
machine code before first execution.  It lives in `libs/warp/` (git subtree).

#### Kernel porting layer

WARP is a C++14 hosted library.  The kernel provides a freestanding porting
layer in `src/kernel/warp/`:

| File                   | Purpose                                                                                                          |
|------------------------|------------------------------------------------------------------------------------------------------------------|
| `compat/`              | nearly 30 freestanding C++14 standard-library headers (type_traits, tuple, array, mutex, atomic, exception, …)         |
| `cxx_abi.cpp`          | Exception ABI: `__cxa_throw` longjmps to a per-thread `warp_setjmp` checkpoint — no Dwarf/SJLJ unwinder needed |
| `link.cpp`             | Host-call wrappers and the symbol table; `link_ipc.cpp`, `link_dma.cpp`, and `link_rtc.cpp` hold the IPC, DMA, and clock wrappers |
| `ring3_trampolines.c`  | The ring-3 stubs ([WARP Ring3 Implementation](31-warp-ring3-implementation.md))                                   |
| `exception_checkpoint.c`, `cxa_guard.h` | The per-thread checkpoint and log line, and the function-local static guards                     |
| `kernel_logger.cpp`, `log_line.c` | The `vb::ILogger` every module logs through, and the per-thread line that writes each statement once |
| `shim.cpp`             | Two-tier kernel allocator (slab ≤ 112 bytes, page allocator for larger blocks), `operator new/delete`            |
| `mem_utils_kernel.cpp` | `vb::MemUtils` + `ExecutableMemory` backed by the physical frame allocator — no `<iostream>` or pthreads                    |
| `linker_stubs.cpp`     | `malloc`, `free`, `memchr`, RTTI vtables; no other POSIX function is defined                 |

`src/kernel/warp_driver.cpp` implements the full `wasm_driver_t` API using
`vb::WasmModule` as the backing runtime.

#### Exception boundary

WARP throws C++ exceptions internally.  These are contained within the
`warp_driver` layer via a `warp_setjmp` checkpoint
(`include/warp_exception.h`). The checkpoint belongs to the calling thread, not
the CPU: a ring-0 WARP call can block in a host call and resume on another CPU,
and must land on its own checkpoint when WARP throws.

```c
warp_exception_checkpoint_t *ckpt = warp_exception_get_checkpoint();
ckpt->active = 1;
if (warp_setjmp(ckpt->jbuf)) {
    /* WARP threw — log and return error */
}
/* WARP API call */
ckpt->active = 0;
```

`__cxa_throw` checks `ckpt->active` and calls `warp_longjmp` if set; without an armed checkpoint it panics.  No
exception ever propagates into C kernel code.

#### Diagnostics

WARP reports a diagnostic (a link failure, a malformed section) as a chain of
`vb::ILogger` pieces ended by a `'\n'` or `vb::endStatement`; in the kernel only
`WasmModule::compile` logs, so AOT loads log nothing. Every module gets the one
kernel logger (`warp/kernel_logger.h`), which keeps no state of its own: the
pieces collect in the calling thread's line (`include/warp_log.h`), owned like
the checkpoint, and each statement reaches the kernel log in one write, tagged
`[warp]`, so a preemption, a migration or another CPU's output cannot split it
([Console I/O](17-console-io-and-character-device.md)). A statement of up to
511 bytes, the line `klog_printf` formats, is one write; a longer one is written
in parts of that size. Text taken from the module (names, signatures) has its
control bytes written as `?`, so it can neither cut a line short nor end the
statement. `__cxa_throw` first writes what a statement it cuts short had
collected, then reports the throw.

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

WARP's global allocator is backed by the two-tier slab + page-allocator.  JIT output
pages are allocated from 256 MB of physical memory upward (`WARP_JIT_PHYS_MIN`); their
kernel physmap alias is read/write and never executable, and stays writable after the
code is emitted (TODO in `mem_utils_kernel.cpp`). A guest, start functions included,
runs in ring 3 against its own mappings of the code and linear memory
([WARP Ring3 Implementation](31-warp-ring3-implementation.md)).

#### Host-call convention

Host functions follow WARP's V1 import convention — `ReturnType fn(Args..., void *ctx)` — where `ctx` is the `WarpCallContext*` that carries the `vb::WasmModule` pointer and calling PID.  Memory pointer arguments are raw i32 WASM offsets translated via `ctx->module->getLinearMemoryRegion(offset, size)`.

#### Known gaps

- `wasmos.console_read` polls the serial source and returns without waiting.
- Refinement TODOs remain in `src/kernel/warp/link.cpp` (window contents on place,
  a separate `irq.configure` capability).
- A guest cannot create threads.
