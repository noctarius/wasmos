/* wasmos_app.h - WASMOS-APP (.wap) package format and runtime instance management.
 *
 * A .wap package is a binary blob with an 8-byte magic "WASMOSAP", a version field,
 * and a section table that carries the WASM or native ELF payload, linker.metadata
 * (TOML driver match data), and optional resource hints.
 *
 * wasmos_app_parse() extracts the sections into a wasmos_app_desc_t without copying;
 * all name/entry/wasm_bytes pointers alias back into the original blob and remain valid
 * only as long as the blob is live.
 *
 * wasmos_app_start() creates a wasm_driver_t (or native_driver) from the descriptor
 * and handles capability granting via an injected callback. */
#ifndef WASMOS_APP_H
#define WASMOS_APP_H

#include <stdint.h>
#include "boot.h"
#include "ipc.h"
#include "subsystem_registry.h"
#include "wasm_driver.h"

/* The on-wire layout -- magic, version, header and record structs, flags, asset
 * bounds -- is shared with the packer and the guest-side reader. */
#include "../../drivers/include/wasmos_wap_format.h"
#include "../../drivers/include/wasmos_signed_file_format.h"

/* Subsystem tags.  A package requests a tag; the registry maps that request to the
 * runtime tag the kernel provides — "WASM" resolves to "WARP", so a portable package
 * asks for "WASM".  Tag bytes are restricted to A-Z, 0-9, '+', '_' and '-'. */
#define WASMOS_SUBSYSTEM_TAG_WASM "WASM"
#define WASMOS_SUBSYSTEM_TAG_WARP "WARP"
#define WASMOS_SUBSYSTEM_TAG_NATIVE "NATIVE"

/* Longest DER SubjectPublicKeyInfo the kernel keeps: a 4096-bit RSA key is 550
 * bytes. */
#define WASMOS_APP_MAX_KEY_DER 600u

/* How far a package is trusted (wasmos_app_trust): WASMOS_APP_TRUST_*. */
#include "image_trust.h"

/* One parsed dependency record.  `name` is not NUL-terminated and points into the
 * parsed blob; `name_len` bounds it. */
typedef struct {
    uint8_t strength; /* WASMOS_APP_DEP_NEEDS / _WANTS / _PROVIDES */
    uint8_t kind;     /* WASMOS_APP_DEP_KIND_NAME / _CLASS */
    const uint8_t* name;
    uint32_t name_len;
} wasmos_app_dep_t;

/* One record of the capability table, as wasmos_app_cap_next reads it: a capability
 * name the package requests and the flags it requests it with.  `name` is a
 * non-NUL-terminated alias into the blob. */
typedef struct {
    const uint8_t* name;
    uint32_t name_len;
    uint32_t flags;
} wasmos_app_cap_request_t;

/* Register windows a driver declares it needs, in the order it addresses them.
 * A driver names windows rather than ports: IO is a fixed range it knows
 * statically (legacy/ISA-compat), BAR is wherever firmware put a BAR of the
 * matched device. Declaration order is the region index used at runtime, so the
 * manifest is where a reader learns what "region 1" means. */
/* WASMOS_APP_REGION_IO / _BAR come from wasmos_driver_abi.h, which the kernel
 * also includes: the same two values name the same concept on both sides of the
 * boundary, so there is one definition rather than two that can drift. */

/* Parsed view of a .wap package.  Every pointer field aliases into the `blob` the
 * descriptor was parsed from and is valid only while that blob is live; the fixed-size
 * tables are copies.  Names are length-counted and not NUL-terminated.  A descriptor
 * owns no storage: it is released by dropping it, and a struct copy is another view
 * of the same blob. */
typedef struct {
    const uint8_t* blob;
    uint32_t blob_size;
    uint32_t flags;
    char subsystem_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    const uint8_t* wasm_bytes;
    uint32_t wasm_size;
    /* The package's compiled binaries: WARP AOT binaries and, in a library
     * package, native payloads (`kind`, WASMOS_APP_COMPILED_KIND_*), one of
     * each kind per architecture, each tagged with the ELF e_machine of the
     * code it holds (EM_X86_64, EM_AARCH64).  WARP records no ISA in a compiled
     * binary, so the tag is the only thing that keeps a binary for one
     * architecture from executing on another; wasmos_app_compiled_for selects
     * an AOT binary by it.  The parser guarantees non-zero sizes and a distinct
     * (kind, machine) per record. */
    uint32_t compiled_count;
    struct {
        uint16_t machine;
        uint16_t kind;
        /* The ABI the binary was built against, never 0: for an AOT binary the
         * host-call table (WASMOS_HOSTCALL_ABI_TAG of the building tree), for a
         * native payload WASMOS_NLIB_ABI_VERSION. */
        uint32_t hostcall_abi;
        /* The optional CPU features of `machine` the code requires
         * (WASMOS_APP_CPU_*); 0, the baseline, for a record before v17. */
        uint32_t cpu_features;
        const uint8_t* bytes;
        uint32_t size;
    } compiled[WASMOS_APP_MAX_COMPILED];
    /* The package's signature record (WASMOS_APP_SIG_*): the signature's bytes, their
     * length and algorithm, the signing key's id, and the length of what it signs,
     * every byte before the record.  signature is NULL and signed_size 0 for an
     * unsigned package.  Parsing locates the record; whether it verifies is
     * wasmos_app_trust's question. */
    const uint8_t* signature;
    uint32_t signature_len;
    uint16_t signature_alg;
    uint8_t signature_key_id[WASMOS_APP_SIG_KEY_ID_LEN];
    uint32_t signed_size;
    const uint8_t* name;
    uint32_t name_len;
    const uint8_t* entry;
    uint32_t entry_len;
    /* min_pages of the STACK / HEAP memory hints, in 4 KiB pages.  0 means the package
     * gave no hint, and wasmos_app_start substitutes 64 KiB. */
    uint32_t stack_pages_hint;
    uint32_t heap_pages_hint;
    uint32_t region_count;
    wasmos_app_region_t regions[WASMOS_APP_MAX_REGIONS];
    uint32_t dep_count;
    wasmos_app_dep_t deps[WASMOS_APP_MAX_DEPS];
    /* The capability table: cap_count records (wasmos_cap_request_t, then the
     * name's bytes) filling exactly cap_records_size bytes at cap_records, in the
     * blob.  Its length follows the header's cap_count, bounded only by the
     * package, and the parser has validated every record's framing;
     * wasmos_app_cap_next reads the records in order.  NULL and 0 for a package
     * that requests none. */
    uint32_t cap_count;
    const uint8_t* cap_records;
    uint32_t cap_records_size;
    /* The asset table (v14): asset_count records in asset_size bytes at
     * `assets`, every record's framing validated -- in bounds, a non-zero format,
     * a well-formed unique name.  The kernel never interprets an asset's bytes;
     * the table is kept only so it can be handed on verbatim.  NULL and 0 for a
     * package without assets. */
    const uint8_t* assets;
    uint32_t asset_count;
    uint32_t asset_size;
    /* The header's native_abi (wasmos_wap_format.h): the system-call table a
     * native payload was built against, 0 for one the ring-0 native loader
     * runs and for every package older than version 16. */
    uint32_t native_abi;
    /* Reserved for future header information.  The .wap format still carries an
     * entry-argument binding section, and the parser still walks it so every
     * following section lands at the right offset, but nothing projects it here:
     * the mechanism it fed -- four spawn arguments delivered in registers -- is
     * inert, since pm_apply_entry_bindings passes zeros and startup values travel
     * in the spawn-info buffer instead.
     *
     * These three words are kept rather than removed so a later header field
     * can claim them without disturbing the struct around them.  Zeroed by
     * wasmos_app_parse; no reader may assume any meaning until one is assigned. */
    uint32_t reserved[3];
} wasmos_app_desc_t;

/* One library of a link set as a subsystem's start hook receives it
 * (docs/architecture/41-dynamic-libraries.md, "Loading at Spawn"): the module
 * bytes and the AOT entry wasmos_app_aot_select chose for the library's own
 * trust. Every pointer points into storage the process manager owns for the
 * life of the instance. */
typedef wasm_driver_library_t wasmos_app_start_library_t;

/* Everything a subsystem's start hook needs, assembled by wasmos_app_start.  All
 * pointers are borrowed for the duration of the call: `name` and `entry_export` point at
 * the instance's own NUL-terminated copies, the byte pointers into the package blob, and
 * `entry_argv` at the instance's argument array.  stack_size and heap_size are in bytes
 * (the descriptor's page hints multiplied by 4096, or 64 KiB when unhinted). */
typedef struct {
    const char* name;
    const uint8_t* module_bytes;
    uint32_t module_size;
    const uint8_t* compiled_bytes;
    uint32_t compiled_size;
    uint32_t compiled_status; /* WASMOS_APP_AOT_* */
    const char* entry_export;
    uint32_t stack_size;
    uint32_t heap_size;
    /* The package header's native_abi (wasmos_app_desc_t.native_abi); read by
     * the native subsystem only. */
    uint32_t native_abi;
    uint32_t entry_argc;
    const uint32_t* entry_argv;
    /* The libraries of the module's link set in load order, library_count of
     * them; NULL and 0 for a module that needs none. Borrowed for the call;
     * the bytes they point at outlive the instance. */
    const wasmos_app_start_library_t* libraries;
    uint32_t library_count;
} wasmos_app_start_params_t;

/* Runtime state of a NATIVE package.  A ring-0 payload runs its entry point during
 * start, so entry_rc caches that result and the subsystem's call_entry hook replays it
 * instead of invoking anything.  A ring-3 payload (ring3 set) is only loaded during
 * start; call_entry enters it in user mode at entry_pc on stack_top and does not
 * return. */
typedef struct {
    uint8_t started;
    uint8_t ring3;
    int32_t entry_rc;
    uint64_t entry_pc;
    uint64_t stack_top;
} wasmos_native_instance_t;

/* Runtime state of a started package.  Which arm is live is decided by the resolved
 * subsystem's uses_wasm_payload, not stored here — only the ops that produced it may
 * read it back. */
typedef union {
    wasm_driver_t wasm;
    wasmos_native_instance_t native;
} wasmos_app_runtime_state_t;

/* Result of resolving a package's subsystem tag against the registry: the tag as
 * requested, the tag the running build maps it to, the broker that services it (empty
 * for builtins), and the handler's behaviour flags copied out of the registry entry.
 * `ops` is borrowed from the registry and stays valid as long as the handler stays
 * registered. */
typedef struct {
    char requested_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    char runtime_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    char broker_name[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    wasmos_subsystem_handler_kind_t kind;
    uint8_t uses_wasm_payload;
    uint8_t needs_runtime_lock;
    uint8_t gates_ready_for_services;
    uint32_t broker_endpoint;
    const wasmos_subsystem_ops_t* ops;
} wasmos_app_subsystem_info_t;

/* Vtable a subsystem implementation registers to own the lifecycle of packages carrying
 * its tag.  The three hooks are called only with a non-NULL `state` belonging to the
 * instance, and `start` must leave `state` in a shape its own `call_entry` and `stop`
 * accept.  start/call_entry return 0 on success and non-zero on failure.  The flag fields
 * describe the handler to the process manager: uses_wasm_payload distinguishes a WASM
 * from a native payload (and is cross-checked against WASMOS_APP_FLAG_NATIVE at resolve
 * time), needs_runtime_lock says calls into the runtime must be serialised, and
 * gates_ready_for_services says a service/driver of this kind signals readiness itself
 * rather than being treated as ready once started.  The ops struct is borrowed by the
 * registry, so it must outlive every instance — statics, not stack values. */
typedef struct wasmos_subsystem_ops wasmos_subsystem_ops_t;
struct wasmos_subsystem_ops {
    const char* tag;
    uint8_t uses_wasm_payload;
    uint8_t needs_runtime_lock;
    uint8_t gates_ready_for_services;
    int (*start)(wasmos_app_runtime_state_t* state, const wasmos_app_start_params_t* params,
                 uint32_t owner_context_id, uint32_t flags);
    /* Run the entry export. Returns 0 when it returned (its i32 result, 0 for
     * an export without one, goes to *out_status), -1 when it could not run or
     * trapped. */
    int (*call_entry)(wasmos_app_runtime_state_t* state, const char* entry_export,
                      uint32_t entry_argc, uint32_t* entry_argv, int32_t* out_status);
    void (*stop)(wasmos_app_runtime_state_t* state);
    /* Whether the runtime provides the function import module.name (non-zero
     * when it does), asked at spawn admission for every function import of a
     * wasm payload (wasmos_app_check_imports). NULL for a subsystem without
     * imports to check: a native image. */
    int (*import_known)(const uint8_t* module, uint32_t module_len, const uint8_t* name,
                        uint32_t name_len);
};

/* What decides a manifest capability beyond its name, passed to the granter with
 * each one: whether the package is signed with the build's key
 * (wasmos_app_signature_valid), and what the process that requested the spawn
 * held when it asked (capability_mask_of; every bit for a spawn the kernel made
 * itself).  `image_name` is the package's name, borrowed and not NUL-terminated,
 * for the granter's log line. */
typedef struct {
    uint8_t image_trust; /* WASMOS_APP_TRUST_* */
    uint32_t requester_cap_mask;
    const uint8_t* image_name;
    uint32_t image_name_len;
} wasmos_app_grant_ctx_t;

/* Policy hook wasmos_app_start calls once per capability-table entry, installed by the
 * process manager via wasmos_app_set_policy_hooks.  `name` is borrowed and not
 * NUL-terminated; `name_len` bounds it.  Returns 0 when the capability was granted; a
 * non-zero return aborts the start with the process partially set up. */
typedef int (*wasmos_app_capability_granter_t)(uint32_t owner_context_id, const uint8_t* name,
                                               uint32_t name_len, uint32_t flags,
                                               const wasmos_app_grant_ctx_t* ctx);

/* How far the package is trusted, WASMOS_APP_TRUST_*.  A signature is looked up by
 * its key id among the keys this kernel trusts -- the build's system key, the one
 * compiled in, and the keys the keyring registered (wasmos_app_trust_register),
 * which yield WASMOS_APP_TRUST_PUBLISHER -- and verified against that key alone; an
 * unknown key, an algorithm this kernel cannot check, or a signature that does not
 * verify is INVALID -- unless the SHA-512 digest of the whole package is on the
 * allowlist (wasmos_app_allow_register), which makes it ALLOWED: admitted, and no
 * more trusted than an unsigned package.  Hashes the whole package, so it costs
 * time proportional to its size: call it once per decision. */
uint32_t wasmos_app_trust(const wasmos_app_desc_t* desc);

/* Make a key, given as its DER SubjectPublicKeyInfo, a trusted publisher key: a
 * package whose signature it verifies is WASMOS_APP_TRUST_PUBLISHER from now on.
 * An Ed25519 key verifies WASMOS_APP_SIG_ALG_ED25519 signatures, an RSA key of
 * 2048 to 4096 bits WASMOS_APP_SIG_ALG_RSA_PSS_SHA512 ones. The kernel derives
 * the key's id itself. Registering a key already registered changes nothing.
 * Returns WASMOS_OK, WASMOS_ERR_KERNEL_SYSTEM_KEY for the system key (compiled
 * in; nothing changes), WASMOS_ERR_KERNEL_KEY_UNSUPPORTED for any other key or
 * one over WASMOS_APP_MAX_KEY_DER bytes, or
 * WASMOS_ERR_KERNEL_KEYRING_FULL. Only the keyring service, which holds
 * keyring.register, reaches this (api->keyring_register_key). */
int wasmos_app_trust_register(const uint8_t* der, uint32_t der_len);

/* 1 when the process with memory context `context_id` holds keyring.register,
 * the capability every keyring_* host call checks before anything else. */
int wasmos_app_keyring_authorized(uint32_t context_id);

/* wasmos_app_trust_register on behalf of the process with memory context
 * `context_id`, which must hold keyring.register: the keyring_register_key host
 * call. WASMOS_ERR_KERNEL_NOT_AUTHORIZED otherwise. `der` is
 * copied before its id is derived, so the caller cannot change it meanwhile. */
int wasmos_app_trust_register_as(uint32_t context_id, const uint8_t* der, uint32_t der_len);

/* Length of a package digest on the allowlist: SHA-512 of every byte of the package
 * file, the signature record included. */
#define WASMOS_APP_PACKAGE_HASH_LEN 64u
/* How many digests the allowlist holds. */
#define WASMOS_APP_MAX_ALLOWED 64u

/* Allow the package whose SHA-512 digest is `hash` (`len` bytes) to start although
 * its signature is verified by no trusted key ("start anyway"): wasmos_app_trust
 * answers WASMOS_APP_TRUST_ALLOWED for it from now on. The digest covers the whole
 * file, so any change to the package makes it INVALID again. A digest already
 * registered changes nothing. Returns WASMOS_OK, WASMOS_ERR_KERNEL_BAD_HASH for a
 * NULL `hash` or a `len` other than WASMOS_APP_PACKAGE_HASH_LEN, or
 * WASMOS_ERR_KERNEL_ALLOWLIST_FULL. */
int wasmos_app_allow_register(const uint8_t* hash, uint32_t len);

/* Withdraw a registered key by its id: packages it signed are INVALID from the next
 * decision on (a running process keeps what it was granted). Returns WASMOS_OK,
 * WASMOS_ERR_KERNEL_SYSTEM_KEY for the compiled-in system key, or
 * WASMOS_ERR_KERNEL_NOT_REGISTERED. */
int wasmos_app_trust_unregister(const uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]);

/* wasmos_app_trust_unregister on behalf of `context_id`, which must hold
 * keyring.register (the keyring_unregister_key host call):
 * WASMOS_ERR_KERNEL_NOT_AUTHORIZED otherwise, WASMOS_ERR_KERNEL_BAD_KEY_ID when
 * `len` is not WASMOS_APP_SIG_KEY_ID_LEN. */
int wasmos_app_trust_unregister_as(uint32_t context_id, const uint8_t* id, uint32_t len);

/* Withdraw a digest from the allowlist: the package is INVALID again from the next
 * decision on. Returns WASMOS_OK, WASMOS_ERR_KERNEL_BAD_HASH for a NULL `hash` or a
 * `len` other than WASMOS_APP_PACKAGE_HASH_LEN, or WASMOS_ERR_KERNEL_NOT_REGISTERED. */
int wasmos_app_allow_unregister(const uint8_t* hash, uint32_t len);

/* wasmos_app_allow_unregister on behalf of `context_id`, which must hold
 * keyring.register (the keyring_disallow_package host call). */
int wasmos_app_allow_unregister_as(uint32_t context_id, const uint8_t* hash, uint32_t len);

/* wasmos_app_allow_register on behalf of the process with memory context
 * `context_id`, which must hold keyring.register: the keyring_allow_package host
 * call. WASMOS_ERR_KERNEL_NOT_AUTHORIZED otherwise. */
int wasmos_app_allow_register_as(uint32_t context_id, const uint8_t* hash, uint32_t len);

/* Decide whether the package may be started: 0 with its trust in *out_trust (when
 * not NULL), or a logged refusal: WASMOS_ERR_PROC_SPAWN_UNTRUSTED when its
 * signature is verified by no trusted key (WASMOS_APP_TRUST_INVALID), or
 * WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM for a native image built for the ring-0
 * loader that the system key did not sign.  *out_trust is set in every case.  An
 * unsigned package is admitted otherwise: it runs from bytecode, or as a ring-3
 * native image, with ipc.basic only.  The process manager calls this once per spawn,
 * before creating the process, so the requester learns of the refusal, and hands
 * the trust to wasmos_app_start: the package is verified once. */
int wasmos_app_admit(const wasmos_app_desc_t* desc, uint32_t* out_trust);

/* The refusal of a package its runtime cannot run, else 0:
 * WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL for a package that imports a
 * function its runtime does not provide, after logging the first such import by
 * name ("[wasmos-app] refused, imports a host call this kernel does not provide
 * (<module>.<name>): <package>"). Asked of the subsystem the package
 * resolves to (its import_known hook), so a package is judged against the runtime
 * that would run it; a native image, a broker subsystem and a payload whose import
 * section does not parse (the runtime refuses that itself) are not refused here.
 * A module that carries dylink.0 is a link set's main module, whose
 * imports may resolve to its libraries: its imports are judged by
 * wasmos_app_check_link_set instead, and this returns 0.
 * Spawn admission calls it after wasmos_app_admit, before a process exists. */
int32_t wasmos_app_check_imports(const wasmos_app_desc_t* desc);

/* One library package of a link set as the process manager holds it: the
 * package bytes, the soname it was found under, and wasmos_app_admit's
 * decision for those bytes. */
typedef struct {
    const uint8_t* blob;
    uint32_t blob_size;
    const uint8_t* soname;
    uint32_t soname_len;
    uint32_t trust; /* WASMOS_APP_TRUST_* */
} wasmos_app_library_t;

/* Admission's import check for a link set (docs/architecture/41-dynamic-
 * libraries.md, "Loading at Spawn" and "Symbol Resolution"): the main package
 * `desc` and its libraries `libs` in load order, each already parsed and
 * admitted. Every member must parse within the link-set profile and have the
 * role its place gives it (dylink_check_roles), every NEEDED name must name a
 * member, and every import of every member must resolve to the link set, a
 * host call the runtime provides (its import_known hook), a weak zero, or,
 * for a library's import from WASMOS_NLIB_IMPORT_MODULE, a native payload its
 * package carries for this kernel and the library's trust
 * (WASMOS_ERR_DL_NATIVE_ABSENT, WASMOS_ERR_DL_NATIVE_IMAGE otherwise).
 * Returns 0, WASMOS_ERR_DL_NOT_LIBRARY for a library package without
 * WASMOS_APP_FLAG_LIBRARY, a WASMOS_ERR_DL_* code from dylink.h, or
 * WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL when the subsystem cannot judge
 * imports; each refusal is logged with the member and, for an import, its
 * name. */
int32_t wasmos_app_check_link_set(const wasmos_app_desc_t* desc, const wasmos_app_library_t* libs,
                                  uint32_t lib_count);

/* The system key's id: the first WASMOS_APP_SIG_KEY_ID_LEN bytes of BLAKE2b-256
 * over the DER SubjectPublicKeyInfo of the compiled-in public key, derived from
 * it on each call. */
void wasmos_app_system_key_id(uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]);

/* A signed file (wasmos_signed_file_format.h) as wasmos_signed_file_verify
 * judged it: its payload, pointing into the file's bytes, how far the kernel
 * trusts it and the key id its signature record names (zero when unsigned). */
typedef struct {
    const uint8_t* payload;
    uint32_t payload_size;
    uint32_t trust; /* WASMOS_APP_TRUST_SYSTEM, _PUBLISHER, _UNSIGNED or _INVALID */
    uint8_t key_id[WASMOS_APP_SIG_KEY_ID_LEN];
} wasmos_signed_file_view_t;

/* Checks the `blob_size`-byte signed file at `blob`: its magic, version and
 * header size, that it is of `kind` (WASMOS_SIGNED_FILE_KIND_*), that header,
 * payload (at most WASMOS_SIGNED_FILE_MAX_PAYLOAD bytes) and signature record
 * add up to the file exactly, and that the record parses as a package's does;
 * then verifies the signature over every byte before the record with the same
 * core and keys as a package's signature (wasmos_app_trust without the
 * allowlist, which names packages by digest). Returns 0 with *out filled, or
 * WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT for a file of another shape. A
 * signature that does not verify is not a failure: it is trust INVALID. */
int wasmos_signed_file_verify(const uint8_t* blob, uint32_t blob_size, uint32_t kind,
                              wasmos_signed_file_view_t* out);

/* 1 when wasmos_app_trust is WASMOS_APP_TRUST_SYSTEM: signed with the build's system
 * key, the only signature that lets a manifest grant itself privilege. */
int wasmos_app_signature_valid(const wasmos_app_desc_t* desc);

/* A started package.  Unlike wasmos_app_desc_t this owns its data: name and entry are
 * NUL-terminated copies, so the instance outliving the package blob is fine.  `active`
 * is 1 between a successful wasmos_app_start and wasmos_app_stop.  entry_argv always
 * holds 4 slots of which the first entry_argc are meaningful. */
typedef struct {
    const wasmos_subsystem_ops_t* ops;
    wasmos_app_runtime_state_t runtime;
    uint8_t active;
    uint32_t flags;
    uint32_t owner_context_id;
    char name[64];
    char entry[64];
    uint32_t entry_argc;
    uint32_t entry_argv[4];
} wasmos_app_instance_t;

/* Validate a .wap blob and fill *out_desc with zero-copy views into it.  The parser walks
 * the blob strictly in packer order — header, name, entry, dependency table, capability
 * table, region table, memory hints, asset table, raw payload bytes, then the AOT table
 * and binaries —
 * bounds-checking each step with overflow-
 * safe 32-bit arithmetic.  Every header count is walked even when this build ignores the
 * section, because skipping one desynchronises the running offset and misreads
 * everything after it.  Returns 0 on success, or a packed code:
 *   WASMOS_ERR_PACKAGE_BAD_HEADER   a NULL argument, a blob shorter than the oldest
 *       header, a bad magic, an unsupported version, a header_size that disagrees with
 *       the version, a count above its table capacity (dependencies, regions, compiled
 *       records, assets), an asset count and size that disagree on being zero, a
 *       library that requests capabilities, regions or an entry, a
 *       NATIVE package that is neither driver nor service, an invalid subsystem tag, or
 *       a name or entry that runs past blob_size;
 *   WASMOS_ERR_PACKAGE_BAD_CAPS     a dependency record with an unknown strength or
 *       kind or a name that is empty or over its kind's limit, or a dependency or
 *       capability record that runs past blob_size -- a cap_count the package's bytes
 *       cannot hold included;
 *   WASMOS_ERR_PACKAGE_BAD_ASSETS   an asset table whose asset_offset is not where the
 *       memory hints end, or whose records run past the package, do not fill it
 *       exactly, or carry a zero format or a malformed or repeated name;
 *   WASMOS_ERR_PACKAGE_BAD_SECTION  an inverted I/O window, a BAR index >= 6, a
 *       compiled record with a zero machine, size or ABI, a kind its package may not
 *       carry or a (kind, machine) already listed, a signature record that is not the
 *       package's last bytes or does not parse, or any of these sections or the payload
 *       running past blob_size.
 * `blob` is borrowed: the descriptor's pointers dangle once the blob is freed or moved. */
int wasmos_app_parse(const uint8_t* blob, uint32_t blob_size, wasmos_app_desc_t* out_desc);

/* Reads the capability record at *cursor of desc's capability table
 * (wasmos_app_desc_t.cap_records) into *out and advances *cursor past it.  The
 * cursor is opaque: a walk starts with *cursor = 0 and passes back only what this
 * function stored, and so yields the cap_count records in package order.
 * Returns 1 with *out filled -- out->name points into the blob -- or 0 past the
 * last record and for a package without capabilities.  A cursor whose record
 * would run past the table reads nothing (0); any other cursor not produced by a
 * walk reads whatever bytes of the table it lands on. */
int wasmos_app_cap_next(const wasmos_app_desc_t* desc, uint32_t* cursor,
                        wasmos_app_cap_request_t* out);

/* One asset of a parsed package, as wasmos_app_asset_find reports it: its
 * WASMOS_APP_ASSET_FORMAT_* format and its size bytes at `data`, which point
 * into the package blob (borrowed like every pointer of the descriptor). */
typedef struct {
    uint32_t format;
    const uint8_t* data;
    uint32_t size;
} wasmos_app_asset_view_t;

/* Find the asset named by the name_len bytes at `name` in `desc`'s asset table
 * (exact, case-sensitive match) and describe it in `out`. The table's framing
 * was validated by wasmos_app_parse; the asset's bytes are not looked at.
 * Returns 0, or -1 for a NULL argument, a name_len of 0 or over
 * WASMOS_APP_ASSET_NAME_MAX, or no asset of that name. */
int wasmos_app_asset_find(const wasmos_app_desc_t* desc, const char* name, uint32_t name_len,
                          wasmos_app_asset_view_t* out);

/* The package's AOT binary for ELF machine `machine` (ARCH_ELF_MACHINE for this
 * kernel): 0 with *bytes and *size set when the package carries one, -1 with
 * both cleared when it does not.  A package without one for this architecture is
 * still runnable from its bytecode. */
int wasmos_app_compiled_for(const wasmos_app_desc_t* desc, uint16_t machine, const uint8_t** bytes,
                            uint32_t* size);

/* What became of a package's AOT binaries (wasmos_app_aot_select). */
#define WASMOS_APP_AOT_ABSENT 0u       /* the package carries none */
#define WASMOS_APP_AOT_SELECTED 1u     /* the binary for this machine is used */
#define WASMOS_APP_AOT_OTHER_ARCH 2u   /* none is for this machine */
#define WASMOS_APP_AOT_UNTRUSTED 3u    /* the package's signature is not trusted */
#define WASMOS_APP_AOT_STALE_ABI 4u    /* compiled against another host-call table */
#define WASMOS_APP_AOT_CPU_FEATURES 5u /* requires a CPU feature not offered */

/* The AOT binary a package of trust level `trust` (wasmos_app_trust) may run as
 * native code on ELF machine `machine`, whose CPUs offer the optional features
 * `cpu_features` (WASMOS_APP_CPU_*; wasm_driver_cpu_features for this
 * kernel): only SYSTEM and PUBLISHER packages qualify, only a binary compiled
 * against this kernel's host-call table (WASMOS_HOSTCALL_ABI_TAG) -- an AOT
 * binary rebinds imports by position, so one compiled against another table
 * would call the wrong host functions -- and only one whose record requires no
 * feature outside `cpu_features`, since its code would execute an instruction
 * the CPU does not implement. *bytes and *size are set for
 * WASMOS_APP_AOT_SELECTED and cleared otherwise, and the status says why.  The
 * package then runs from its bytecode, compiled for the CPU it runs on, so
 * every status but SELECTED costs start-up time, never correctness. */
uint32_t wasmos_app_aot_select(const wasmos_app_desc_t* desc, uint32_t trust, uint16_t machine,
                               uint32_t cpu_features, const uint8_t** bytes, uint32_t* size);

/* What became of a library package's native payloads
 * (wasmos_app_native_select). */
#define WASMOS_APP_NATIVE_ABSENT 0u     /* the package carries none */
#define WASMOS_APP_NATIVE_SELECTED 1u   /* the payload for this machine is used */
#define WASMOS_APP_NATIVE_OTHER_ARCH 2u /* none is for this machine */
#define WASMOS_APP_NATIVE_UNTRUSTED 3u  /* the package's signature is not trusted */
#define WASMOS_APP_NATIVE_STALE_ABI 4u  /* built against another WASMOS_NLIB_ABI_VERSION */

/* The native payload of a native-backed library package
 * (docs/architecture/41-dynamic-libraries.md) of trust level `trust` for ELF
 * machine `machine`, under the gate an AOT binary passes
 * (wasmos_app_aot_select): only a SYSTEM or PUBLISHER package's native code
 * runs, and only a payload built against this kernel's
 * WASMOS_NLIB_ABI_VERSION. *bytes and *size are set for
 * WASMOS_APP_NATIVE_SELECTED and cleared otherwise. Native code has no
 * bytecode to fall back to: a facade that imports from
 * WASMOS_NLIB_IMPORT_MODULE loads only with SELECTED, and the link set is
 * refused with WASMOS_ERR_DL_NATIVE_ABSENT otherwise. */
uint32_t wasmos_app_native_select(const wasmos_app_desc_t* desc, uint32_t trust, uint16_t machine,
                                  const uint8_t** bytes, uint32_t* size);

/* How a native package's payload is run (wasmos_app_native_privilege). */
#define WASMOS_APP_NATIVE_RING0 0 /* the ring-0 loader calls it on its process thread */
#define WASMOS_APP_NATIVE_RING3 1 /* the ring-3 loader enters it in user mode */

/* Which native loader runs `native_abi`, the header field of a NATIVE package
 * (wasmos_wap_format.h): WASMOS_APP_NATIVE_RING3 for this kernel's
 * WASMOS_NATIVE_SYSCALL_ABI_TAG, WASMOS_APP_NATIVE_RING0 for 0 -- an image not
 * yet moved to ring 3 (#175) -- and WASMOS_ERR_DRIVER_ABI_MISMATCH for any
 * other value: an image built against a system-call table this kernel does
 * not have, whose calls would mean something else here.
 * TODO(#175): an untagged image still runs in ring 0; it is refused once
 * every native image is built for ring 3 (phase P6). */
int32_t wasmos_app_native_privilege(uint32_t native_abi);

/* Index into info's boot module table of the WASMOS-APP whose embedded app name
 * is the name_len bytes at `name`, or 0xFFFFFFFF when the table holds none (or
 * info carries no module table). A module that does not parse is skipped. The
 * first match wins; app names in one boot image are unique by construction. */
uint32_t wasmos_app_boot_module_index(const boot_info_t* info, const char* name, uint32_t name_len);

/* Register the built-in subsystem handlers (NATIVE, the generic "WASM" tag, and the
 * concrete tag of the runtime this build uses).  Idempotent and internally locked, so
 * repeat calls after the first success are no-ops.  Returns 0 on success, -1 if a
 * registration fails — in which case the initialised flag stays clear and a later call
 * retries. */
int wasmos_app_init_subsystems(void);

/* Add a subsystem handler mapping the package-facing request_tag to runtime_tag, backed
 * by `ops`.  The behaviour flags are taken from `ops`, which is stored by pointer and
 * must outlive every package started through it.  Returns 0 on success, -1 on a NULL ops
 * or a registry rejection (unknown/duplicate tag, table full). */
int wasmos_subsystem_register(const char* request_tag, const char* runtime_tag,
                              const wasmos_subsystem_ops_t* ops);

/* Resolve desc->subsystem_tag through the registry into *out_info.  Returns 0 on
 * success, -1 on a NULL argument, an unregistered tag, or a payload-kind mismatch — a
 * package flagged WASMOS_APP_FLAG_NATIVE must resolve to a handler with
 * uses_wasm_payload == 0 and vice versa. */
int wasmos_app_resolve_subsystem(const wasmos_app_desc_t* desc,
                                 wasmos_app_subsystem_info_t* out_info);

/* Whether the spawner must wait for this package to announce readiness itself rather
 * than treating a successful start as ready.  Returns 1 when it must, 0 when it must not
 * — including for any package that is neither a service nor a driver — and -1 when the
 * descriptor is NULL, its subsystem does not resolve, or the handler is broker-backed
 * rather than built in.  Three-valued: test for 1, not for truthiness. */
int wasmos_app_requires_explicit_ready(const wasmos_app_desc_t* desc);

/* Start `desc` into `instance` on behalf of owner_context_id: copy the name and entry
 * export, grant every requested capability through the installed policy hook, resolve
 * the subsystem, and call its start hook.  `init_argv`
 * supplies the entry-point arguments; at most 4 are kept and init_argc is clamped to 4.
 * `desc` and `init_argv` are borrowed for the call only.  Returns 0 with instance->active
 * set, or a negative packed code (listed in wasmos_app.c) on a NULL argument,
 * owner_context_id 0, a name or entry that does not fit the instance's 64-byte
 * fields, a `trust` wasmos_app_admit refuses this package at (refused and logged as
 * it does), a missing policy hook, a refused capability grant, an
 * unresolved or broker-backed subsystem, or a failing start hook.  The dependency table
 * is not consulted.  On failure the instance is left inactive, but capabilities already
 * granted are not rolled back.
 *
 * `trust` is what wasmos_app_admit decided for these same bytes; the package is not
 * verified again.  It decides the AOT binary and, with requester_cap_mask -- what
 * the process that asked for this spawn held when it asked (wasmos_app_grant_ctx_t)
 * -- every capability.
 *
 * `libs` are the libraries of the package's link set in load order, lib_count of
 * them (NULL and 0 for a package that needs none), already admitted and checked
 * with wasmos_app_check_link_set; each library's AOT entry is chosen for its own
 * trust. Their bytes must outlive the instance. */
int wasmos_app_start(wasmos_app_instance_t* instance, const wasmos_app_desc_t* desc,
                     uint32_t owner_context_id, uint32_t requester_cap_mask, uint32_t trust,
                     const uint32_t* init_argv, uint32_t init_argc,
                     const wasmos_app_library_t* libs, uint32_t lib_count);

/* Invoke the started instance's entry export through its subsystem's call_entry hook,
 * with the arguments captured at start.  Returns 0 when the entry returned, and
 * *out_status holds what it returned (its i32 result, 0 for an entry without one);
 * else a packed app_entry code (abi/errors.yaml): NOT_STARTED when the instance is
 * NULL, inactive or has no call_entry hook, or the hook's own code for an entry that
 * could not run or trapped.  Blocks for as long as the guest entry point runs. */
int wasmos_app_call_entry(wasmos_app_instance_t* instance, int32_t* out_status);

/* Stop a started instance through its subsystem's stop hook and clear its runtime
 * bookkeeping.  Idempotent: a NULL or already-inactive instance is ignored.  Does not
 * release the capabilities wasmos_app_start granted. */
void wasmos_app_stop(wasmos_app_instance_t* instance);

/* Install the process-wide capability granter wasmos_app_start uses.  NULL makes a
 * package that requests any capability fail to start.  Last call wins; the hook is
 * global, not per instance. */
void wasmos_app_set_policy_hooks(wasmos_app_capability_granter_t capability_granter);

#endif
