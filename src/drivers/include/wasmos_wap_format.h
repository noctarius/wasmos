/* wasmos_wap_format.h - the on-wire layout of a WASMOS-APP (.wap) package.
 *
 * The single definition of the container's bytes, shared by everything that
 * writes or reads one: the packer (scripts/make_wasmos_app.c, built for the
 * host), the kernel parser (src/kernel/wasmos_app.c), the libsys package reader
 * (wasmos/wap_meta.h) and the host unit tests. Depends on <stdint.h> only, so
 * every one of them can include it. docs/architecture/13-runtime-and-packaging.md
 * owns the format's contract; this header is its byte layout.
 *
 * A package is, in this order:
 *
 *   wasmos_app_header_t
 *   name bytes, entry-export bytes            (header name_len / entry_len)
 *   dep_count  x (wasmos_app_dep_record_t + name bytes)
 *   cap_count  x (wasmos_cap_request_t + name bytes)
 *   region_count x wasmos_app_region_t
 *   mem_hint_count x wasmos_mem_hint_t
 *   asset_count x (wasmos_app_asset_record_t + name bytes + data bytes)
 *   the WASM or ELF payload                   (header wasm_size)
 *   compiled_count x wasmos_app_compiled_record_t, then the binaries the
 *   records describe, in their order: WARP AOT binaries and, in a library
 *   package, native payloads (WASMOS_APP_COMPILED_KIND_*)
 *   the signature record, if signature_size != 0
 *
 * Every record is packed and little-endian. Names are raw bytes with no
 * terminator, bounded by their length field. */
#ifndef WASMOS_WAP_FORMAT_H
#define WASMOS_WAP_FORMAT_H

#include <stdint.h>

/* First 8 bytes of every package, compared byte for byte (not NUL-terminated). */
#define WASMOS_APP_MAGIC "WASMOSAP"
#define WASMOS_APP_MAGIC_LEN 8u
/* The container version a packer writes. A version is bound to an exact
 * header_size, so a blob whose header_size disagrees is rejected rather than
 * reinterpreted. */
#define WASMOS_APP_VERSION 17u
/* The oldest version a parser accepts. Versions 14 and 15 share one header,
 * which ends at asset_size; versions 16 and 17 append native_abi. A version 14
 * package has no record kinds: every compiled record is a WARP AOT binary and
 * the record's kind field is not read. Before version 17 a compiled record
 * ends at hostcall_abi (wasmos_app_compiled_record_size) and its cpu_features
 * read as 0, the baseline. */
#define WASMOS_APP_VERSION_MIN 14u
/* On-wire width of the subsystem tag. */
#define WASMOS_APP_SUBSYSTEM_TAG_LEN 8u

/* Header flags. DRIVER / SERVICE / APP / LIBRARY are the package kind; exactly
 * one is set.
 * NATIVE marks an ELF payload and is valid only with DRIVER or SERVICE.
 * WANTS_TTY and WANTS_GUI are requests the package makes of its spawner:
 * WANTS_TTY asks for a controlling TTY (the process manager fills
 * spawn_info.tty); WANTS_GUI says the package draws through the compositor and
 * has no use for a terminal. The two are independent and both may be set.
 * TODO(#535): no spawner acts on WANTS_GUI yet; the process manager is to refuse
 * it while no display provider ("fb") is registered, retryably. */
#define WASMOS_APP_FLAG_DRIVER (1u << 0)
#define WASMOS_APP_FLAG_SERVICE (1u << 1)
#define WASMOS_APP_FLAG_APP (1u << 2)
#define WASMOS_APP_FLAG_NEEDS_PRIV (1u << 3)
#define WASMOS_APP_FLAG_NATIVE (1u << 4)
#define WASMOS_APP_FLAG_STORAGE_BOOTSTRAP (1u << 5)
#define WASMOS_APP_FLAG_WANTS_TTY (1u << 6)
#define WASMOS_APP_FLAG_WANTS_GUI (1u << 7)
/* A library package (.wlp; docs/architecture/41-dynamic-libraries.md): loaded
 * into the link set of a process that needs it, never spawned. It is a kind of
 * its own -- none of DRIVER / SERVICE / APP is set beside it -- and carries no
 * capabilities, no regions, and none of NATIVE, NEEDS_PRIV, STORAGE_BOOTSTRAP,
 * WANTS_TTY and WANTS_GUI. Its entry is empty. A kernel that predates the flag
 * refuses to spawn it because no spawnable kind is set, so the flag needs no
 * format version of its own. */
#define WASMOS_APP_FLAG_LIBRARY (1u << 8)

/* Most compiled records one package carries: a WARP AOT binary per
 * architecture it ships compiled code for (v12; each tagged with its host-call
 * table since v13) and, in a library package, a native payload per
 * architecture (v15). */
#define WASMOS_APP_MAX_COMPILED 4u

/* `kind` of a compiled record (v15). A package carries at most one record of
 * each kind per machine.
 *   AOT     a WARP AOT binary of the package's wasm module; `abi` is the
 *           host-call table it was compiled against (WASMOS_HOSTCALL_ABI_TAG).
 *   NATIVE  the native payload of a native-backed library
 *           (docs/architecture/41-dynamic-libraries.md): an ELF64 ET_DYN image
 *           of the record's machine that the package's wasm module, its
 *           facade, calls through imports of module WASMOS_NLIB_IMPORT_MODULE
 *           (wasmos/native_lib.h); `abi` is WASMOS_NLIB_ABI_VERSION. Valid in a
 *           library package only. */
#define WASMOS_APP_COMPILED_KIND_AOT 0u
#define WASMOS_APP_COMPILED_KIND_NATIVE 1u

/* `kind` values of a memory-hint record in the blob.  Only STACK and HEAP are consumed
 * by the parser (as min_pages); the others are parsed for section walking and ignored. */
#define WASMOS_APP_MEM_HINT_LINEAR 0u
#define WASMOS_APP_MEM_HINT_STACK 1u
#define WASMOS_APP_MEM_HINT_HEAP 2u
#define WASMOS_APP_MEM_HINT_IPC 3u
#define WASMOS_APP_MEM_HINT_DEVICE 4u

/* The signature record that ends a signed package: a 20-byte head -- u16
 * algorithm, u16 signature length, the 16-byte id of the signing key -- then the
 * signature, over every byte of the package before the record.  The header's
 * signature_size is the record's whole length.  The head is not signed: the
 * algorithm and key id only say where to look, and naming the wrong ones makes
 * verification fail.  A key's id is the first 16 bytes of the BLAKE2b-256 hash of
 * its DER SubjectPublicKeyInfo, so the keyring and the packer derive it alike. */
#define WASMOS_APP_SIG_HEAD_LEN 20u
#define WASMOS_APP_SIG_KEY_ID_LEN 16u
/* Ed25519 (RFC 8032), over the signed bytes themselves. */
#define WASMOS_APP_SIG_ALG_ED25519 1u
#define WASMOS_APP_SIG_ED25519_LEN 64u
/* RSA-PSS with SHA-512, over the SHA-512 digest of the signed bytes. */
#define WASMOS_APP_SIG_ALG_RSA_PSS_SHA512 2u
#define WASMOS_APP_SIG_RSA_MIN_LEN 256u
#define WASMOS_APP_SIG_RSA_MAX_LEN 512u

/* Most dependency records one package carries.  A header dep_count above it makes
 * a parser reject the whole package rather than truncate -- a truncated table would
 * desynchronise the section walk.  The capability records have no such bound:
 * cap_count is limited only by the records fitting in the package.
 * TODO(#1247): a fixed bound, shared with the watched-spawn reply's dependency
 * table (SPAWN_WATCH_DEPS_MAX); a package cannot declare a seventeenth
 * dependency until that reply carries a variable-length table. */
#define WASMOS_APP_MAX_DEPS 16u

/* Dependency declarations (the manifest's [deps] table, v10+).  A record names a
 * service by NAME (as registered with the process manager) or a service CLASS, never a
 * binary.  `strength` says what the package does with it:
 *   NEEDS     it cannot do its job without one; a supervisor orders shutdown and
 *             restarts by it, and the build rejects a cycle of NEEDS edges;
 *   WANTS     it uses one when present and degrades without it;
 *   PROVIDES  it registers that name or joins that class itself.
 * The records are data only: neither the parser nor the process manager gates a
 * start on them -- a package follows its peers at run time (service-name watches).
 * Name lengths are bounded by the registry's limits: WASMOS_APP_DEP_NAME_MAX for a
 * name, WASMOS_APP_DEP_CLASS_MAX for a class (both excluding a terminator). */
#define WASMOS_APP_DEP_NEEDS 1u
#define WASMOS_APP_DEP_WANTS 2u
#define WASMOS_APP_DEP_PROVIDES 3u
#define WASMOS_APP_DEP_KIND_NAME 1u
#define WASMOS_APP_DEP_KIND_CLASS 2u
#define WASMOS_APP_DEP_NAME_MAX 35u  /* WASMOS_SVC_NAME_MAX - 1 */
#define WASMOS_APP_DEP_CLASS_MAX 15u /* WASMOS_SVC_CLASS_MAX - 1 */

/* Capacity of the region table; a header region_count above this rejects the package. */
#define WASMOS_APP_MAX_REGIONS 4u

/* One declared register window, and also the on-wire record — a parser copies it
 * verbatim out of the blob.  For WASMOS_APP_REGION_IO, [first, last] is an inclusive
 * legacy I/O port range and bar_index is unused; first > last is rejected.  For
 * WASMOS_APP_REGION_BAR, bar_index selects one of the matched device's 6 BARs (>= 6 is
 * rejected) and first/last are unused. */
typedef struct {
    uint8_t kind; /* WASMOS_APP_REGION_* */
    uint8_t bar_index;
    uint16_t first;
    uint16_t last;
} wasmos_app_region_t;

/* The fixed head of a package. */
typedef struct __attribute__((packed)) {
    char magic[8];
    uint16_t version;     /* WASMOS_APP_VERSION */
    uint16_t header_size; /* sizeof(wasmos_app_header_t) */
    uint32_t flags;       /* WASMOS_APP_FLAG_* */
    uint32_t name_len;
    uint32_t entry_len;
    uint32_t wasm_size;
    uint32_t dep_count;
    uint32_t cap_count;
    uint32_t mem_hint_count;
    /* WARP AOT binaries after the payload; 0 when none. */
    uint32_t compiled_count;
    char subsystem_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN]; /* ASCII, NUL-padded */
    uint32_t region_count;
    /* 0 for an unsigned package, else the length of the signature record that
     * ends the package, over every byte before it, this header included. */
    uint32_t signature_size;
    /* The asset table (v14): asset_count records occupying exactly asset_size
     * bytes from byte asset_offset, which is where the mem hints end. Absolute
     * offset and size let a reader fetch the table with one read after the
     * header, without walking the sections before it. All three are 0 for a
     * package without assets. */
    uint32_t asset_count;
    uint32_t asset_offset;
    uint32_t asset_size;
    /* The system-call table a native payload was built against (v16):
     * WASMOS_NATIVE_SYSCALL_ABI_TAG (abi/generated/c/wasmos_syscall_ids.h) for
     * an image that runs in ring 3 through the libsys_native start file, 0 for
     * any other package. A native package with a non-zero value the kernel
     * does not have is refused (WASMOS_ERR_DRIVER_ABI_MISMATCH); one with 0
     * is run by the ring-0 native loader (#175). Read as 0 in a v14 or v15
     * package, which ends before it. */
    uint32_t native_abi;
} wasmos_app_header_t;

/* The header_size a package of `version` carries, or 0 for a version no
 * parser accepts: a version is bound to exactly one header length. */
static inline uint32_t wasmos_app_header_size(uint32_t version) {
    if (version < WASMOS_APP_VERSION_MIN || version > WASMOS_APP_VERSION) {
        return 0u;
    }
    return version >= 16u ? (uint32_t)sizeof(wasmos_app_header_t)
                          : (uint32_t)sizeof(wasmos_app_header_t) - (uint32_t)sizeof(uint32_t);
}

/* Dependency record, followed by name_len name bytes. */
typedef struct __attribute__((packed)) {
    uint8_t strength; /* WASMOS_APP_DEP_NEEDS / _WANTS / _PROVIDES */
    uint8_t kind;     /* WASMOS_APP_DEP_KIND_NAME / _CLASS */
    uint16_t name_len;
} wasmos_app_dep_record_t;

/* Capability request, followed by name_len name bytes. */
typedef struct __attribute__((packed)) {
    uint32_t name_len;
    uint32_t flags;
} wasmos_cap_request_t;

/* Memory hint: kind is WASMOS_APP_MEM_HINT_*, min_pages a count of 4 KiB pages
 * (0 = unspecified); max_pages is written as 0 and not read. */
typedef struct __attribute__((packed)) {
    uint32_t kind;
    uint32_t min_pages;
    uint32_t max_pages;
} wasmos_mem_hint_t;

/* One compiled-table record: the ELF e_machine of the binary's code, what the
 * binary is (WASMOS_APP_COMPILED_KIND_*; written as 0 and not read in a
 * version 14 package), its byte length, the ABI it was built against, never
 * 0: the host-call table of an AOT binary, WASMOS_NLIB_ABI_VERSION of a
 * native payload, and (v17) the optional CPU features of `machine` the code
 * executes instructions of (WASMOS_APP_CPU_*): a kernel runs an AOT binary
 * only on a system whose every CPU implements them all, and compiles the
 * module at load otherwise. 0 is the architecture's baseline, which every
 * supported CPU executes; written as 0 for a native payload and not read. */
typedef struct __attribute__((packed)) {
    uint16_t machine;
    uint16_t kind;
    uint32_t size;
    uint32_t hostcall_abi;
    uint32_t cpu_features;
} wasmos_app_compiled_record_t;

/* The on-wire length of one compiled record in a package of `version`: a
 * record before version 17 ends at hostcall_abi. */
static inline uint32_t wasmos_app_compiled_record_size(uint32_t version) {
    return version >= 17u
               ? (uint32_t)sizeof(wasmos_app_compiled_record_t)
               : (uint32_t)sizeof(wasmos_app_compiled_record_t) - (uint32_t)sizeof(uint32_t);
}

/* Optional CPU features an AOT binary may require (cpu_features of a compiled
 * record), one namespace per record machine. A feature this kernel does not
 * know is one it does not offer, so the binary is compiled at load instead.
 *   AARCH64_LSE  EM_AARCH64: FEAT_LSE (ARMv8.1 Large System Extensions), the
 *                CAS and LD<op>/SWP atomics WARP emits for the wasm atomic
 *                read-modify-writes (vb::CpuFeature::AARCH64_LSE). */
#define WASMOS_APP_CPU_AARCH64_LSE (1u << 0)

/* One asset: a named blob the package carries for whoever presents it -- its
 * app manifest, its icons. The kernel validates an asset's framing and never
 * interprets its bytes; the signature covers them like every other byte.
 * Followed by name_len name bytes, then size data bytes. */
typedef struct __attribute__((packed)) {
    uint16_t format; /* WASMOS_APP_ASSET_FORMAT_*; never 0 */
    uint16_t name_len;
    uint32_t size;
} wasmos_app_asset_record_t;

/* Asset formats. A parser checks only that the format is non-zero, so a new
 * format needs no kernel change; readers skip formats they do not know. */
#define WASMOS_APP_ASSET_FORMAT_CBOR 1u
#define WASMOS_APP_ASSET_FORMAT_SVG 2u
#define WASMOS_APP_ASSET_FORMAT_TVG 3u

/* Bounds on the asset table, enforced by the kernel parser and the packer.
 * A name is 1..WASMOS_APP_ASSET_NAME_MAX bytes of [A-Za-z0-9._-], does not start
 * with '.', and is unique within its package. */
#define WASMOS_APP_MAX_ASSETS 32u
#define WASMOS_APP_ASSET_NAME_MAX 63u
#define WASMOS_APP_MAX_ASSET_BYTES (1u << 20)

/* The asset holding the package's app manifest: a CBOR map in the restricted,
 * deterministic encoding docs/architecture/13-runtime-and-packaging.md
 * specifies ("App Manifest"). */
#define WASMOS_APP_MANIFEST_ASSET "app.manifest"
/* Largest app manifest the packer writes and a reader accepts. */
#define WASMOS_APP_MANIFEST_MAX 16384u

#endif
