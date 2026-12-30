/* wasmos_app.c - WASMOS-APP (.wap) package parser and instance launcher.
 * wasmos_app_parse() validates the magic/version and builds a wasmos_app_desc_t
 * with zero-copy pointers into the blob.  wasmos_app_start() creates the WASM
 * driver instance, grants capabilities, and prepares entry args. */
#include "arch/arch_cpu.h"
#include "capability.h"
#include "dylink.h"
#include "klog.h"
#include "kmem.h"
#include "native_driver.h"
#include "native_lib.h"
#include "serial.h"
#include "sync/spinlock.h"
#include "subsystem_registry.h"
#include "wasmos_app.h"
#include "wasmos_exec_format.h"
#include "wasm_imports.h"
#include "../../abi/generated/c/wasmos_hostcall_ids.h"
#include "../../abi/generated/c/wasmos_syscall_ids.h"
#include "monocypher-ed25519.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha512.h"
#include <string.h>

/* The build's system signing key (its id is derived from it,
 * wasmos_app_system_key_id), generated from the system seed by make_wasmos_app
 * --pubkey-c (WASMOS_SIGNING_KEY in Kconfig): the one
 * key compiled into the kernel. Every other trusted key, the build's app key
 * included, reaches the kernel through the keyring. */
extern const uint8_t wasmos_image_signing_pubkey[32];

/*
 * WASMOS-APP parsing is kept separate from process-manager policy so the binary
 * format stays testable and reusable. This file validates container structure,
 * exposes parsed descriptors, and translates metadata into runtime startup.
 */

/* The container layout (wasmos_app_header_t and every record) is
 * wasmos_wap_format.h, shared with the packer and the guest-side reader.  The
 * parser accepts WASMOS_APP_VERSION_MIN to WASMOS_APP_VERSION; a container at
 * any other version is rejected by the version check rather than
 * reinterpreted. */

static wasmos_app_capability_granter_t g_capability_granter;
static uint8_t g_subsystems_initialized;
static ksync_spinlock_t g_subsystem_lock; /* zero storage is unlocked; no init */

#define WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG WASMOS_SUBSYSTEM_TAG_WARP

static int wasmos_wasm_subsystem_start(wasmos_app_runtime_state_t* state,
                                       const wasmos_app_start_params_t* params,
                                       uint32_t owner_context_id, uint32_t flags) {
    wasm_driver_manifest_t manifest;
    (void)flags;
    if (!state || !params) {
        return WASMOS_INVAL;
    }
    manifest.name = params->name;
    manifest.module_bytes = params->module_bytes;
    manifest.module_size = params->module_size;
    manifest.compiled_bytes = params->compiled_bytes;
    manifest.compiled_size = params->compiled_size;
    manifest.compiled_status = params->compiled_status;
    manifest.stack_size = params->stack_size;
    manifest.heap_size = params->heap_size;
    manifest.libraries = params->libraries;
    manifest.library_count = params->library_count;
    return wasm_driver_start(&state->wasm, &manifest, owner_context_id);
}

static int wasmos_wasm_subsystem_call_entry(wasmos_app_runtime_state_t* state,
                                            const char* entry_export, uint32_t entry_argc,
                                            uint32_t* entry_argv, int32_t* out_status) {
    if (!state) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    return wasm_driver_call_unlocked(
        &state->wasm, entry_export, entry_argc, entry_argv, out_status);
}

static void wasmos_wasm_subsystem_stop(wasmos_app_runtime_state_t* state) {
    if (!state) {
        return;
    }
    wasm_driver_stop(&state->wasm);
}

/* Contract on the declaration in wasmos_app.h. */
int32_t wasmos_app_native_privilege(uint32_t native_abi) {
    if (native_abi == 0u) {
        return WASMOS_APP_NATIVE_RING0;
    }
    return native_abi == WASMOS_NATIVE_SYSCALL_ABI_TAG ? WASMOS_APP_NATIVE_RING3
                                                       : WASMOS_ERR_DRIVER_ABI_MISMATCH;
}

/* A ring-0 native module runs its whole entry inside the start hook: the
 * start fails only when the image could not be run (native_driver_start), and
 * the entry's own status is kept for wasmos_native_subsystem_call_entry. A
 * ring-3 one is only loaded here (native_driver_load_ring3); the call_entry
 * hook enters it. The header's native_abi decides which
 * (wasmos_app_native_privilege). */
static int wasmos_native_subsystem_start(wasmos_app_runtime_state_t* state,
                                         const wasmos_app_start_params_t* params,
                                         uint32_t owner_context_id, uint32_t flags) {
    int32_t entry_status = 0;
    (void)flags;
    if (!state || !params) {
        return WASMOS_INVAL;
    }
    const int32_t privilege = wasmos_app_native_privilege(params->native_abi);
    if (privilege < 0) {
        klog_printf("[wasmos-app] %s: built for system-call table %08x, not this kernel's\n",
                    params->name ? params->name : "?",
                    (unsigned)params->native_abi);
        return privilege;
    }
    if (privilege == WASMOS_APP_NATIVE_RING3) {
        native_ring3_image_t image;
        int32_t rc = native_driver_load_ring3(owner_context_id,
                                              params->module_bytes,
                                              params->module_size,
                                              params->name,
                                              params->stack_size,
                                              &image);
        if (rc != 0) {
            return rc;
        }
        state->native.started = 1;
        state->native.ring3 = 1;
        state->native.entry_rc = 0;
        state->native.entry_pc = image.entry_pc;
        state->native.stack_top = image.stack_top;
        return 0;
    }
    int rc = native_driver_start(owner_context_id,
                                 params->module_bytes,
                                 params->module_size,
                                 params->name,
                                 params->entry_argv,
                                 params->entry_argc,
                                 &entry_status);
    if (rc != 0) {
        return rc;
    }
    state->native.started = 1;
    state->native.ring3 = 0;
    state->native.entry_rc = entry_status;
    return 0;
}

/* Ring 0: the status the native entry returned during the start, as the
 * entry's result, which the process manager makes the exit status. Ring 3:
 * enters the loaded image in user mode (native_driver_enter_ring3); it does not
 * return then, and the process ends through the EXIT system call or a fault.
 * Returns only when that entry is refused, with its code. */
static int wasmos_native_subsystem_call_entry(wasmos_app_runtime_state_t* state,
                                              const char* entry_export, uint32_t entry_argc,
                                              uint32_t* entry_argv, int32_t* out_status) {
    (void)entry_export;
    (void)entry_argc;
    (void)entry_argv;
    if (out_status) {
        *out_status = 0;
    }
    if (!state || !state->native.started) {
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    if (state->native.ring3) {
        return native_driver_enter_ring3(state->native.entry_pc, state->native.stack_top);
    }
    if (out_status) {
        *out_status = state->native.entry_rc;
    }
    return 0;
}

static void wasmos_native_subsystem_stop(wasmos_app_runtime_state_t* state) {
    if (!state) {
        return;
    }
    state->native.started = 0;
    state->native.ring3 = 0;
    state->native.entry_rc = 0;
    state->native.entry_pc = 0;
    state->native.stack_top = 0;
}

static const wasmos_subsystem_ops_t g_wasmos_wasm_subsystem_ops = {
    .tag = WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG,
    .uses_wasm_payload = 1u,
    .needs_runtime_lock = 1u,
    .gates_ready_for_services = 1u,
    .start = wasmos_wasm_subsystem_start,
    .call_entry = wasmos_wasm_subsystem_call_entry,
    .stop = wasmos_wasm_subsystem_stop,
    .import_known = wasm_driver_import_known,
};

static const wasmos_subsystem_ops_t g_wasmos_native_subsystem_ops = {
    .tag = WASMOS_SUBSYSTEM_TAG_NATIVE,
    .uses_wasm_payload = 0u,
    .needs_runtime_lock = 0u,
    .gates_ready_for_services = 1u,
    .start = wasmos_native_subsystem_start,
    .call_entry = wasmos_native_subsystem_call_entry,
    .stop = wasmos_native_subsystem_stop,
};

static void copy_subsystem_tag(char* dst, const char* src) {
    if (!dst) {
        return;
    }
    /* Zero-fill the whole field, then truncate-copy the tag into it. */
    memset(dst, 0, WASMOS_APP_SUBSYSTEM_TAG_LEN + 1);
    (void)str_copy(dst, WASMOS_APP_SUBSYSTEM_TAG_LEN + 1, src);
}

static int subsystem_tag_has_valid_char(char c) {
    return ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || c == '+' || c == '_' ||
           c == '-';
}

static int subsystem_tag_validate_bytes(const char* tag, uint32_t len) {
    int saw_nul = 0;
    if (!tag || len == 0) {
        return -1;
    }
    for (uint32_t i = 0; i < len; ++i) {
        char c = tag[i];
        if (c == '\0') {
            saw_nul = 1;
            continue;
        }
        if (saw_nul || !subsystem_tag_has_valid_char(c)) {
            return -1;
        }
    }
    return tag[0] == '\0' ? -1 : 0;
}

static void subsystem_tag_default_for_flags(uint32_t flags,
                                            char out_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1]) {
    copy_subsystem_tag(out_tag,
                       (flags & WASMOS_APP_FLAG_NATIVE) != 0 ? WASMOS_SUBSYSTEM_TAG_NATIVE
                                                             : WASMOS_SUBSYSTEM_TAG_WASM);
}

static int check_u32_add(uint32_t a, uint32_t b, uint32_t* out) {
    uint64_t sum = (uint64_t)a + (uint64_t)b;
    if (sum > 0xFFFFFFFFULL) {
        return -1;
    }
    *out = (uint32_t)sum;
    return 0;
}

static int check_bounds(uint32_t offset, uint32_t size, uint32_t blob_size) {
    /* All variable-sized sections are bounds-checked with 32-bit arithmetic
     * overflow protection before any pointer arithmetic is trusted. */
    uint32_t end = 0;
    if (check_u32_add(offset, size, &end) != 0) {
        return -1;
    }
    if (end > blob_size) {
        return -1;
    }
    return 0;
}

static int wasmos_subsystem_register_locked(const char* request_tag, const char* runtime_tag,
                                            const wasmos_subsystem_ops_t* ops) {
    if (!ops) {
        return -1;
    }
    return wasmos_subsystem_registry_register_builtin(request_tag,
                                                      runtime_tag,
                                                      ops->uses_wasm_payload,
                                                      ops->needs_runtime_lock,
                                                      ops->gates_ready_for_services,
                                                      ops);
}

/* Registers a BUILTIN subsystem handler under request_tag, taking its payload,
 * locking and readiness properties from *ops.
 *
 * ops is borrowed and stored by pointer, so the vtable must be statically
 * allocated or otherwise outlive the registry.  Registering a tag that already
 * exists is decided by the registry, not here.
 *
 * Returns 0 on success and -1 for a NULL ops or a registry rejection.  Takes the
 * subsystem lock, which it also initialises on first use. */
int wasmos_subsystem_register(const char* request_tag, const char* runtime_tag,
                              const wasmos_subsystem_ops_t* ops) {
    int rc = -1;
    ksync_spinlock_lock(&g_subsystem_lock);
    rc = wasmos_subsystem_register_locked(request_tag, runtime_tag, ops);
    ksync_spinlock_unlock(&g_subsystem_lock);
    return rc;
}

static int wasmos_register_builtin_subsystems(void) {
    if (wasmos_subsystem_register_locked(WASMOS_SUBSYSTEM_TAG_NATIVE,
                                         WASMOS_SUBSYSTEM_TAG_NATIVE,
                                         &g_wasmos_native_subsystem_ops) != 0 ||
        wasmos_subsystem_register_locked(WASMOS_SUBSYSTEM_TAG_WASM,
                                         WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG,
                                         &g_wasmos_wasm_subsystem_ops) != 0 ||
        wasmos_subsystem_register_locked(WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG,
                                         WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG,
                                         &g_wasmos_wasm_subsystem_ops) != 0) {
        return -1;
    }
    if (wasmos_subsystem_register_locked(
            "WARP+JIT", WASMOS_ACTIVE_WASM_SUBSYSTEM_TAG, &g_wasmos_wasm_subsystem_ops) != 0) {
        return -1;
    }
    return 0;
}

static int wasmos_register_builtin_subsystems_once_locked(void) {
    if (g_subsystems_initialized) {
        return 0;
    }
    if (wasmos_register_builtin_subsystems() != 0) {
        return -1;
    }
    g_subsystems_initialized = 1u;
    return 0;
}

/* Registers the built-in subsystem handlers — the native one, the generic
 * "WASM" tag, and the WARP tags "WARP" and "WARP+JIT".  Idempotent: a second call sees the
 * initialised flag and returns 0 without re-registering.
 *
 * Must run before any package is resolved, since wasmos_app_resolve_subsystem
 * fails for a tag with no handler.  Returns 0 on success and -1 if any
 * registration failed, in which case the flag stays clear and a later call
 * retries from the beginning — over registrations that already succeeded. */
int wasmos_app_init_subsystems(void) {
    int rc = -1;
    ksync_spinlock_lock(&g_subsystem_lock);
    rc = wasmos_register_builtin_subsystems_once_locked();
    ksync_spinlock_unlock(&g_subsystem_lock);
    return rc;
}

/* Copies the subsystem entry for `request_tag` into *out; 0 on success, -1 when
 * the tag is unknown.  The copy is the registry's contract -- see
 * wasmos_subsystem_registry_find -- because a broker entry dies with its
 * registering context. */
static int wasmos_app_find_subsystem_handler(const char* request_tag,
                                             wasmos_subsystem_registry_entry_t* out) {
    if (!request_tag || !out) {
        return -1;
    }
    return wasmos_subsystem_registry_find(request_tag, out);
}

/* Whether an asset name is 1..WASMOS_APP_ASSET_NAME_MAX bytes of [A-Za-z0-9._-]
 * not starting with '.' (wasmos_wap_format.h). */
static int asset_name_valid(const uint8_t* name, uint32_t len) {
    if (len == 0u || len > WASMOS_APP_ASSET_NAME_MAX || name[0] == '.') {
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* Validates the asset table: `count` records filling exactly `size` bytes at
 * `table`, each with a non-zero format, a valid name no earlier record carries,
 * and its data inside the table.  The bytes of an asset are not read.  Returns 0
 * when the table is well-formed. */
static int asset_table_valid(const uint8_t* table, uint32_t size, uint32_t count) {
    uint32_t off = 0;
    for (uint32_t i = 0; i < count; ++i) {
        wasmos_app_asset_record_t rec;
        if (check_bounds(off, sizeof(rec), size) != 0) {
            return -1;
        }
        memcpy(&rec, table + off, sizeof(rec));
        off += (uint32_t)sizeof(rec);
        if (rec.format == 0u || check_bounds(off, rec.name_len, size) != 0) {
            return -1;
        }
        const uint8_t* name = table + off;
        if (!asset_name_valid(name, rec.name_len)) {
            return -1;
        }
        off += rec.name_len;
        if (check_bounds(off, rec.size, size) != 0) {
            return -1;
        }
        off += rec.size;
        /* Unique names: walk the records before this one again. */
        uint32_t prev = 0;
        for (uint32_t j = 0; j < i; ++j) {
            wasmos_app_asset_record_t p;
            memcpy(&p, table + prev, sizeof(p));
            const uint8_t* pname = table + prev + sizeof(p);
            if (p.name_len == rec.name_len && memcmp(pname, name, rec.name_len) == 0) {
                return -1;
            }
            prev += (uint32_t)sizeof(p) + p.name_len + p.size;
        }
    }
    return off == size ? 0 : -1;
}

int wasmos_app_asset_find(const wasmos_app_desc_t* desc, const char* name, uint32_t name_len,
                          wasmos_app_asset_view_t* out) {
    uint32_t off = 0;
    if (!desc || !name || !out || name_len == 0u || name_len > WASMOS_APP_ASSET_NAME_MAX ||
        !desc->assets) {
        return -1;
    }
    for (uint32_t i = 0; i < desc->asset_count; ++i) {
        wasmos_app_asset_record_t rec;
        memcpy(&rec, desc->assets + off, sizeof(rec));
        const uint8_t* rec_name = desc->assets + off + sizeof(rec);
        const uint8_t* data = rec_name + rec.name_len;
        if (rec.name_len == name_len && memcmp(rec_name, name, name_len) == 0) {
            out->format = rec.format;
            out->data = data;
            out->size = rec.size;
            return 0;
        }
        off += (uint32_t)sizeof(rec) + rec.name_len + rec.size;
    }
    return -1;
}

/* A dependency record's fixed fields: a known strength and kind, and a name that
 * is non-empty and within the registry limit for its kind. Returns 0 or -1. */
static int dep_record_valid(const wasmos_app_dep_record_t* dep) {
    uint32_t max_len;
    if (dep->strength != WASMOS_APP_DEP_NEEDS && dep->strength != WASMOS_APP_DEP_WANTS &&
        dep->strength != WASMOS_APP_DEP_PROVIDES) {
        return -1;
    }
    if (dep->kind == WASMOS_APP_DEP_KIND_NAME) {
        max_len = WASMOS_APP_DEP_NAME_MAX;
    } else if (dep->kind == WASMOS_APP_DEP_KIND_CLASS) {
        max_len = WASMOS_APP_DEP_CLASS_MAX;
    } else {
        return -1;
    }
    return (dep->name_len == 0u || dep->name_len > max_len) ? -1 : 0;
}

/* A signature record (WASMOS_APP_SIG_*) and what it signs: the bytes before it.
 * The one shape a package and a signed file (wasmos_signed_file_format.h)
 * share, so both are checked by the same verify core. */
typedef struct {
    const uint8_t* signed_bytes;
    uint32_t signed_size;
    const uint8_t* signature;
    uint32_t signature_len;
    uint16_t alg;
    uint8_t key_id[WASMOS_APP_SIG_KEY_ID_LEN];
} wasmos_sig_view_t;

/* Parses the `record_size`-byte signature record that follows the first
 * `signed_size` bytes of `blob` (which the caller has bounded): u16 algorithm,
 * u16 signature length, the key id, then the signature, whose length must be
 * the record's remainder and fit its algorithm (an Ed25519 signature is
 * WASMOS_APP_SIG_ED25519_LEN bytes, an RSA-PSS one
 * WASMOS_APP_SIG_RSA_MIN_LEN..MAX_LEN). Returns 0 with *out filled, or -1. */
static int wasmos_sig_record_parse(const uint8_t* blob, uint32_t signed_size, uint32_t record_size,
                                   wasmos_sig_view_t* out) {
    uint16_t head[2];
    if (record_size < WASMOS_APP_SIG_HEAD_LEN) {
        return -1;
    }
    memcpy(head, &blob[signed_size], sizeof(head));
    if (WASMOS_APP_SIG_HEAD_LEN + (uint32_t)head[1] != record_size) {
        return -1;
    }
    if (head[0] == WASMOS_APP_SIG_ALG_ED25519) {
        if (head[1] != WASMOS_APP_SIG_ED25519_LEN) {
            return -1;
        }
    } else if (head[0] == WASMOS_APP_SIG_ALG_RSA_PSS_SHA512) {
        if (head[1] < WASMOS_APP_SIG_RSA_MIN_LEN || head[1] > WASMOS_APP_SIG_RSA_MAX_LEN) {
            return -1;
        }
    } else {
        return -1;
    }
    out->signed_bytes = blob;
    out->signed_size = signed_size;
    out->alg = head[0];
    out->signature_len = head[1];
    memcpy(out->key_id, &blob[signed_size + 4u], WASMOS_APP_SIG_KEY_ID_LEN);
    out->signature = &blob[signed_size + WASMOS_APP_SIG_HEAD_LEN];
    return 0;
}

/* Parses a WASMOS-APP container into *out_desc.  The versions from
 * WASMOS_APP_VERSION_MIN to WASMOS_APP_VERSION are accepted, each bound to its
 * header_size (wasmos_app_header_size).
 *
 * NOTHING IS COPIED: the descriptor's name, entry export, dependency names,
 * capability records, payload and compiled-code pointers all point INTO `blob`,
 * which is borrowed.  The descriptor is valid only while that blob stays mapped
 * and unmodified, and the caller must not free it while a descriptor refers to
 * it.
 *
 * Every variable-length field is bounds-checked against blob_size, and counts
 * above the descriptor's fixed table sizes are refused, so a malformed or
 * hostile package is rejected rather than parsed off the end.  The capability
 * table has no fixed size: cap_count is bounded by the package's bytes.
 *
 * Returns 0, or a packed WASMOS_ERR_PACKAGE_* code naming the part that failed
 * (wasmos_app.h). */
int wasmos_app_parse(const uint8_t* blob, uint32_t blob_size, wasmos_app_desc_t* out_desc) {
    if (!blob || !out_desc || blob_size < wasmos_app_header_size(WASMOS_APP_VERSION_MIN)) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    const wasmos_app_header_t* hdr = (const wasmos_app_header_t*)blob;
    uint32_t version = hdr->version;
    uint32_t header_size = 0;
    uint32_t flags = 0;
    uint32_t name_len = 0;
    uint32_t entry_len = 0;
    uint32_t wasm_size = 0;
    uint32_t dep_count = 0;
    uint32_t cap_count = 0;
    uint32_t mem_hint_count = 0;
    uint32_t compiled_count = 0;
    char subsystem_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    subsystem_tag_default_for_flags(0, subsystem_tag);
    uint32_t region_count = 0;
    if (version < WASMOS_APP_VERSION_MIN || version > WASMOS_APP_VERSION) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    header_size = hdr->header_size;
    if (header_size != wasmos_app_header_size(version) || header_size > blob_size) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    flags = hdr->flags;
    name_len = hdr->name_len;
    entry_len = hdr->entry_len;
    wasm_size = hdr->wasm_size;
    dep_count = hdr->dep_count;
    cap_count = hdr->cap_count;
    mem_hint_count = hdr->mem_hint_count;
    region_count = hdr->region_count;
    if (region_count > WASMOS_APP_MAX_REGIONS) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    compiled_count = hdr->compiled_count;
    if (compiled_count > WASMOS_APP_MAX_COMPILED) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    for (uint32_t i = 0; i < WASMOS_APP_SUBSYSTEM_TAG_LEN; ++i) {
        subsystem_tag[i] = hdr->subsystem_tag[i];
    }
    subsystem_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN] = '\0';
    for (uint32_t i = 0; i < 8; ++i) {
        if ((uint8_t)hdr->magic[i] != (uint8_t)WASMOS_APP_MAGIC[i]) {
            return WASMOS_ERR_PACKAGE_BAD_HEADER;
        }
    }
    /* TODO(#1247): dep_count is bounded by the descriptor's fixed table; a
     * package with more dependency records is refused. */
    if (dep_count > WASMOS_APP_MAX_DEPS) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    if (hdr->asset_count > WASMOS_APP_MAX_ASSETS || hdr->asset_size > WASMOS_APP_MAX_ASSET_BYTES ||
        (hdr->asset_count == 0u) != (hdr->asset_size == 0u)) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    /* A library package is its own kind and requests nothing of a spawner
     * (wasmos_wap_format.h, WASMOS_APP_FLAG_LIBRARY). */
    if ((flags & WASMOS_APP_FLAG_LIBRARY) != 0u &&
        ((flags & ~WASMOS_APP_FLAG_LIBRARY) != 0u || cap_count != 0u || region_count != 0u ||
         entry_len != 0u)) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    /* Native payloads are privileged and valid for driver/service kinds. */
    if ((flags & WASMOS_APP_FLAG_NATIVE) &&
        !(flags & (WASMOS_APP_FLAG_DRIVER | WASMOS_APP_FLAG_SERVICE))) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    if (subsystem_tag_validate_bytes(subsystem_tag, WASMOS_APP_SUBSYSTEM_TAG_LEN) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }

    out_desc->dep_count = 0;
    out_desc->cap_count = 0;
    out_desc->cap_records = 0;
    out_desc->cap_records_size = 0;
    out_desc->native_abi = version >= 16u ? hdr->native_abi : 0u;
    out_desc->reserved[0] = 0u;
    out_desc->reserved[1] = 0u;
    out_desc->reserved[2] = 0u;

    /* The parser walks the blob linearly in the same order the packer writes it:
     * fixed header, name, entry, dependency table, capability table, region table,
     * mem hints, asset table, then raw WASM bytes.  The dependency and
     * capability records each carry a variable-length name, so every count in the
     * header has to be walked or `off` desynchronises and every later section is
     * misread. */
    uint32_t off = header_size;
    if (check_bounds(off, name_len, blob_size) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    const uint8_t* name = &blob[off];
    off += name_len;

    if (check_bounds(off, entry_len, blob_size) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_HEADER;
    }
    const uint8_t* entry = &blob[off];
    off += entry_len;

    for (uint32_t i = 0; i < dep_count; ++i) {
        if (check_bounds(off, sizeof(wasmos_app_dep_record_t), blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        const wasmos_app_dep_record_t* dep = (const wasmos_app_dep_record_t*)&blob[off];
        off += sizeof(wasmos_app_dep_record_t);
        if (dep_record_valid(dep) != 0 || check_bounds(off, dep->name_len, blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        out_desc->deps[i].strength = dep->strength;
        out_desc->deps[i].kind = dep->kind;
        out_desc->deps[i].name = &blob[off];
        out_desc->deps[i].name_len = dep->name_len;
        off += dep->name_len;
        out_desc->dep_count++;
    }

    /* The capability table is as long as cap_count says, bounded by the package
     * alone: every record takes at least its fixed part, so a count the bytes
     * left cannot hold is refused before the walk.  The descriptor keeps a view
     * of the validated records rather than a copy (wasmos_app_cap_next). */
    if (cap_count > (blob_size - off) / (uint32_t)sizeof(wasmos_cap_request_t)) {
        return WASMOS_ERR_PACKAGE_BAD_CAPS;
    }
    const uint32_t cap_records_off = off;
    for (uint32_t i = 0; i < cap_count; ++i) {
        if (check_bounds(off, sizeof(wasmos_cap_request_t), blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        const wasmos_cap_request_t* cap = (const wasmos_cap_request_t*)&blob[off];
        off += sizeof(wasmos_cap_request_t);
        if (check_bounds(off, cap->name_len, blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_CAPS;
        }
        off += cap->name_len;
    }
    out_desc->cap_count = cap_count;
    out_desc->cap_records = cap_count != 0u ? &blob[cap_records_off] : 0;
    out_desc->cap_records_size = off - cap_records_off;

    out_desc->region_count = 0;
    for (uint32_t i = 0; i < region_count; ++i) {
        if (check_bounds(off, sizeof(wasmos_app_region_t), blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        const wasmos_app_region_t* r = (const wasmos_app_region_t*)&blob[off];
        /* An inverted window would grant nothing and hide the typo. */
        if (r->kind == WASMOS_APP_REGION_IO && r->first > r->last) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        if (r->kind == WASMOS_APP_REGION_BAR && r->bar_index >= 6u) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        out_desc->regions[i] = *r;
        out_desc->region_count++;
        off += sizeof(wasmos_app_region_t);
    }

    uint32_t stack_pages_hint = 0;
    uint32_t heap_pages_hint = 0;
    for (uint32_t i = 0; i < mem_hint_count; ++i) {
        if (check_bounds(off, sizeof(wasmos_mem_hint_t), blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        const wasmos_mem_hint_t* hint = (const wasmos_mem_hint_t*)&blob[off];
        off += sizeof(wasmos_mem_hint_t);
        if (hint->kind == WASMOS_APP_MEM_HINT_STACK) {
            stack_pages_hint = hint->min_pages;
        } else if (hint->kind == WASMOS_APP_MEM_HINT_HEAP) {
            heap_pages_hint = hint->min_pages;
        }
    }

    /* The asset table starts exactly where the mem hints end: the header's
     * offset is what lets a reader skip the walk above, so it must agree with
     * the walk. */
    const uint8_t* assets = 0;
    if (hdr->asset_count != 0u) {
        if (hdr->asset_offset != off || check_bounds(off, hdr->asset_size, blob_size) != 0 ||
            asset_table_valid(&blob[off], hdr->asset_size, hdr->asset_count) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_ASSETS;
        }
        assets = &blob[off];
        off += hdr->asset_size;
    } else if (hdr->asset_offset != 0u) {
        return WASMOS_ERR_PACKAGE_BAD_ASSETS;
    }

    if (check_bounds(off, wasm_size, blob_size) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_SECTION;
    }

    const uint8_t* wasm_bytes = &blob[off];
    off += wasm_size;

    /* The compiled table, then the binaries it describes, in its order. A
     * version 14 record has no kind: it is an AOT binary. A record before
     * version 17 has no cpu_features: its code is the baseline. A native
     * payload belongs to a library package only, whose wasm module is its
     * facade (wasmos_wap_format.h, WASMOS_APP_COMPILED_KIND_NATIVE). */
    uint32_t rec_size = wasmos_app_compiled_record_size(version);
    uint32_t table_size = compiled_count * rec_size;
    if (check_bounds(off, table_size, blob_size) != 0) {
        return WASMOS_ERR_PACKAGE_BAD_SECTION;
    }
    const uint8_t* table = &blob[off];
    off += table_size;
    for (uint32_t i = 0; i < compiled_count; ++i) {
        wasmos_app_compiled_record_t rec;
        memset(&rec, 0, sizeof(rec));
        memcpy(&rec, table + i * rec_size, rec_size);
        uint16_t kind = version >= 15u ? rec.kind : (uint16_t)WASMOS_APP_COMPILED_KIND_AOT;
        if (rec.machine == 0u || rec.size == 0u || rec.hostcall_abi == 0u ||
            check_bounds(off, rec.size, blob_size) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        if (kind != WASMOS_APP_COMPILED_KIND_AOT &&
            (kind != WASMOS_APP_COMPILED_KIND_NATIVE || (flags & WASMOS_APP_FLAG_LIBRARY) == 0u ||
             wasm_size == 0u)) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        for (uint32_t j = 0; j < i; ++j) {
            if (out_desc->compiled[j].machine == rec.machine &&
                out_desc->compiled[j].kind == kind) {
                return WASMOS_ERR_PACKAGE_BAD_SECTION;
            }
        }
        out_desc->compiled[i].machine = rec.machine;
        out_desc->compiled[i].kind = kind;
        out_desc->compiled[i].hostcall_abi = rec.hostcall_abi;
        out_desc->compiled[i].cpu_features = rec.cpu_features;
        out_desc->compiled[i].bytes = &blob[off];
        out_desc->compiled[i].size = rec.size;
        off += rec.size;
    }

    /* An optional signature record (WASMOS_APP_SIG_*), which must be exactly the
     * last bytes of the blob, so a signed package carries no byte its signature does
     * not cover.  An unsigned package's trailing bytes are not read. */
    const uint8_t* signature = 0;
    uint32_t signature_len = 0;
    uint16_t signature_alg = 0;
    uint32_t signed_size = 0;
    if (hdr->signature_size != 0u) {
        wasmos_sig_view_t sig;
        if (check_bounds(off, hdr->signature_size, blob_size) != 0 ||
            off + hdr->signature_size != blob_size ||
            wasmos_sig_record_parse(blob, off, hdr->signature_size, &sig) != 0) {
            return WASMOS_ERR_PACKAGE_BAD_SECTION;
        }
        signature_alg = sig.alg;
        signature_len = sig.signature_len;
        memcpy(out_desc->signature_key_id, sig.key_id, WASMOS_APP_SIG_KEY_ID_LEN);
        signature = sig.signature;
        signed_size = off;
    }

    out_desc->blob = blob;
    out_desc->blob_size = blob_size;
    out_desc->flags = flags;
    copy_subsystem_tag(out_desc->subsystem_tag, subsystem_tag);
    out_desc->name = name;
    out_desc->name_len = name_len;
    out_desc->entry = entry;
    out_desc->entry_len = entry_len;
    out_desc->wasm_bytes = wasm_bytes;
    out_desc->wasm_size = wasm_size;
    out_desc->compiled_count = compiled_count;
    out_desc->signature = signature;
    out_desc->signature_len = signature_len;
    out_desc->signature_alg = signature_alg;
    out_desc->signed_size = signed_size;
    out_desc->stack_pages_hint = stack_pages_hint;
    out_desc->heap_pages_hint = heap_pages_hint;
    out_desc->assets = assets;
    out_desc->asset_count = hdr->asset_count;
    out_desc->asset_size = hdr->asset_size;
    return 0;
}

int wasmos_app_cap_next(const wasmos_app_desc_t* desc, uint32_t* cursor,
                        wasmos_app_cap_request_t* out) {
    if (!desc || !cursor || !out || !desc->cap_records) {
        return 0;
    }
    /* The parser validated the framing of every record a walk from 0 reaches;
     * the bounds are checked again so a cursor whose record would run past the
     * table reads nothing rather than past cap_records_size. */
    const uint32_t at = *cursor;
    if (check_bounds(at, sizeof(wasmos_cap_request_t), desc->cap_records_size) != 0) {
        return 0;
    }
    wasmos_cap_request_t rec;
    memcpy(&rec, desc->cap_records + at, sizeof(rec));
    const uint32_t name_at = at + (uint32_t)sizeof(rec);
    if (check_bounds(name_at, rec.name_len, desc->cap_records_size) != 0) {
        return 0;
    }
    out->name = desc->cap_records + name_at;
    out->name_len = rec.name_len;
    out->flags = rec.flags;
    *cursor = name_at + rec.name_len;
    return 1;
}

int wasmos_app_compiled_for(const wasmos_app_desc_t* desc, uint16_t machine, const uint8_t** bytes,
                            uint32_t* size) {
    *bytes = 0;
    *size = 0;
    for (uint32_t i = 0; i < desc->compiled_count; ++i) {
        if (desc->compiled[i].kind == WASMOS_APP_COMPILED_KIND_AOT &&
            desc->compiled[i].machine == machine) {
            *bytes = desc->compiled[i].bytes;
            *size = desc->compiled[i].size;
            return 0;
        }
    }
    return -1;
}

/* Whether a package's AOT code may run. AOT code executes as native code and
 * skips every check WARP's compiler would have emitted for the bytecode, so it
 * is trusted like a native image: only a package signed by a trusted key
 * qualifies -- the system key or a publisher's -- whatever capabilities it asks
 * for. */
static int wasmos_app_aot_trusted(uint32_t trust) {
    return trust == WASMOS_APP_TRUST_SYSTEM || trust == WASMOS_APP_TRUST_PUBLISHER;
}

uint32_t wasmos_app_aot_select(const wasmos_app_desc_t* desc, uint32_t trust, uint16_t machine,
                               uint32_t cpu_features, const uint8_t** bytes, uint32_t* size) {
    *bytes = 0;
    *size = 0;
    uint32_t aot_count = 0;
    for (uint32_t i = 0; i < desc->compiled_count; ++i) {
        aot_count += desc->compiled[i].kind == WASMOS_APP_COMPILED_KIND_AOT ? 1u : 0u;
    }
    if (aot_count == 0) {
        return WASMOS_APP_AOT_ABSENT;
    }
    if (!wasmos_app_aot_trusted(trust)) {
        return WASMOS_APP_AOT_UNTRUSTED;
    }
    for (uint32_t i = 0; i < desc->compiled_count; ++i) {
        if (desc->compiled[i].kind != WASMOS_APP_COMPILED_KIND_AOT ||
            desc->compiled[i].machine != machine) {
            continue;
        }
        if (desc->compiled[i].hostcall_abi != WASMOS_HOSTCALL_ABI_TAG) {
            return WASMOS_APP_AOT_STALE_ABI;
        }
        if ((desc->compiled[i].cpu_features & ~cpu_features) != 0u) {
            return WASMOS_APP_AOT_CPU_FEATURES;
        }
        *bytes = desc->compiled[i].bytes;
        *size = desc->compiled[i].size;
        return WASMOS_APP_AOT_SELECTED;
    }
    return WASMOS_APP_AOT_OTHER_ARCH;
}

uint32_t wasmos_app_native_select(const wasmos_app_desc_t* desc, uint32_t trust, uint16_t machine,
                                  const uint8_t** bytes, uint32_t* size) {
    *bytes = 0;
    *size = 0;
    uint32_t native_count = 0;
    for (uint32_t i = 0; i < desc->compiled_count; ++i) {
        native_count += desc->compiled[i].kind == WASMOS_APP_COMPILED_KIND_NATIVE ? 1u : 0u;
    }
    if (native_count == 0) {
        return WASMOS_APP_NATIVE_ABSENT;
    }
    if (!wasmos_app_aot_trusted(trust)) {
        return WASMOS_APP_NATIVE_UNTRUSTED;
    }
    for (uint32_t i = 0; i < desc->compiled_count; ++i) {
        if (desc->compiled[i].kind != WASMOS_APP_COMPILED_KIND_NATIVE ||
            desc->compiled[i].machine != machine) {
            continue;
        }
        if (desc->compiled[i].hostcall_abi != WASMOS_NLIB_ABI_VERSION) {
            return WASMOS_APP_NATIVE_STALE_ABI;
        }
        *bytes = desc->compiled[i].bytes;
        *size = desc->compiled[i].size;
        return WASMOS_APP_NATIVE_SELECTED;
    }
    return WASMOS_APP_NATIVE_OTHER_ARCH;
}

/* Looks up the registered handler for a package's subsystem tag and copies its
 * properties into *out_info.
 *
 * It also CHECKS CONSISTENCY: a package flagged native must resolve to a handler
 * that takes no wasm payload, and a non-native package to one that does.  A
 * mismatch is refused, so a native binary cannot be handed to a wasm runtime or
 * the reverse.
 *
 * out_info->ops points at the handler's borrowed vtable and is valid only while
 * the registry entry lives; the tag strings are copied into out_info.
 *
 * Returns 0 on success and -1 for a NULL argument, an unregistered tag, or the
 * native/payload mismatch. */
int wasmos_app_resolve_subsystem(const wasmos_app_desc_t* desc,
                                 wasmos_app_subsystem_info_t* out_info) {
    if (!desc || !out_info) {
        return -1;
    }
    wasmos_subsystem_registry_entry_t handler;
    if (wasmos_app_find_subsystem_handler(desc->subsystem_tag, &handler) != 0) {
        return -1;
    }
    if (((desc->flags & WASMOS_APP_FLAG_NATIVE) != 0) != (handler.uses_wasm_payload == 0u)) {
        return -1;
    }
    copy_subsystem_tag(out_info->requested_tag, handler.request_tag);
    copy_subsystem_tag(out_info->runtime_tag, handler.runtime_tag);
    copy_subsystem_tag(out_info->broker_name, handler.broker_name);
    out_info->kind = handler.kind;
    out_info->uses_wasm_payload = handler.uses_wasm_payload;
    out_info->needs_runtime_lock = handler.needs_runtime_lock;
    out_info->gates_ready_for_services = handler.gates_ready_for_services;
    out_info->broker_endpoint = handler.broker_endpoint;
    out_info->ops = handler.ops;
    return 0;
}

/* Whether the spawner must wait for this package to announce readiness rather
 * than treating a successful start as ready.
 *
 * THREE-VALUED: 1 yes, 0 no, and -1 for "cannot tell" — a NULL desc, a subsystem
 * that does not resolve, a non-builtin handler, or a builtin without a vtable.
 * A caller that tests `!= 0` treats the error as a yes.
 *
 * Only drivers and services can require it; an ordinary application is always 0.
 * Among those, the handler's gates_ready_for_services decides. */
int wasmos_app_requires_explicit_ready(const wasmos_app_desc_t* desc) {
    wasmos_app_subsystem_info_t info;
    if (!desc) {
        return -1;
    }
    if (wasmos_app_resolve_subsystem(desc, &info) != 0) {
        return -1;
    }
    if (info.kind != WASMOS_SUBSYSTEM_HANDLER_BUILTIN || !info.ops) {
        return -1;
    }
    if ((desc->flags & (WASMOS_APP_FLAG_SERVICE | WASMOS_APP_FLAG_DRIVER)) == 0) {
        return 0;
    }
    return info.gates_ready_for_services ? 1 : 0;
}

/* Invokes the instance's entry export through its subsystem vtable, with uniform
 * diagnostic framing around the call so every package kind logs the same way.
 *
 * BLOCKS for the whole life of the export, which for a service or driver is
 * usually its entire run.  Returns 0 when the entry returned (its result in
 * *out_status), else a packed app_entry code (abi/errors.yaml): the subsystem's
 * own, or NOT_STARTED without calling anything when the instance is inactive,
 * has no vtable, or its vtable has no call_entry. */
int wasmos_app_call_entry(wasmos_app_instance_t* instance, int32_t* out_status) {
    if (out_status) {
        *out_status = 0;
    }
    if (!instance || !instance->active || !instance->ops || !instance->ops->call_entry) {
        trace_write("[wasmos-app] entry skipped (inactive)\n");
        return WASMOS_ERR_APP_ENTRY_NOT_STARTED;
    }
    trace_do(
        klog_printf("[wasmos-app] entry start %s export=%s\n", instance->name, instance->entry));
    /* Entry dispatch is centralized here so drivers, services, and applications
     * all produce the same diagnostic framing around their actual export call. */
    int rc = instance->ops->call_entry(&instance->runtime,
                                       instance->entry,
                                       instance->entry_argc,
                                       instance->entry_argv,
                                       out_status);
    trace_do(klog_printf("[wasmos-app] entry rc=%016llx\n[wasmos-app] entry %s %s\n",
                         (unsigned long long)(uint32_t)rc,
                         rc == 0 ? "ok" : "failed",
                         instance->name));
    return rc;
}

/* Keys the keyring service registered (wasmos_app_trust_register): publishers'
 * keys, the build's app key among them, each Ed25519 or RSA. A key is added once
 * and never removed while the system runs; the table is read on every signed
 * spawn and written only at registration, both under g_trusted_keys_lock. An RSA
 * key is kept as its DER SubjectPublicKeyInfo and parsed when a signature is
 * checked against it. */
#define WASMOS_APP_MAX_TRUSTED_KEYS 32u
static struct {
    uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN];
    uint16_t alg; /* WASMOS_APP_SIG_ALG_* the key verifies */
    uint16_t der_len;
    uint8_t der[WASMOS_APP_MAX_KEY_DER];
} g_trusted_keys[WASMOS_APP_MAX_TRUSTED_KEYS];
static uint32_t g_trusted_key_count;
static ksync_spinlock_t g_trusted_keys_lock; /* zero storage is unlocked; no init */

/* DER SubjectPublicKeyInfo of an Ed25519 key (RFC 8410): this prefix, then the
 * 32-byte key. */
static const uint8_t k_ed25519_spki_prefix[12] = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

/* The key id of a DER SubjectPublicKeyInfo (WASMOS_APP_SIG_KEY_ID_LEN bytes of
 * BLAKE2b-256 over it), as the packer and the keyring derive it. */
static void wasmos_app_key_id(const uint8_t* der, uint32_t der_len,
                              uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof(hash), der, der_len);
    memcpy(id, hash, WASMOS_APP_SIG_KEY_ID_LEN);
}

/* The AlgorithmIdentifier an RSA SubjectPublicKeyInfo opens with:
 * SEQUENCE { OID 1.2.840.113549.1.1.1 (rsaEncryption), NULL }. */
static const uint8_t k_rsa_spki_algorithm[15] = {
    0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00};

/* 1 when `der` is shaped as an RSA SubjectPublicKeyInfo -- an outer SEQUENCE
 * whose length covers exactly the rest, opening with the rsaEncryption
 * AlgorithmIdentifier -- rather than any other RSA encoding mbedTLS would also
 * parse (a bare PKCS#1 RSAPublicKey), whose id no package would ever name. */
static int wasmos_app_is_rsa_spki(const uint8_t* der, uint32_t der_len) {
    if (der_len < 2u || der[0] != 0x30u) {
        return 0;
    }
    uint32_t len = der[1];
    uint32_t head = 2u;
    if (len == 0x81u && der_len >= 3u) {
        len = der[2];
        head = 3u;
    } else if (len == 0x82u && der_len >= 4u) {
        len = ((uint32_t)der[2] << 8) | der[3];
        head = 4u;
    } else if (len >= 0x80u) {
        return 0;
    }
    return head + len == der_len && der_len >= head + sizeof(k_rsa_spki_algorithm) &&
           memcmp(der + head, k_rsa_spki_algorithm, sizeof(k_rsa_spki_algorithm)) == 0;
}

/* The signature algorithm a DER SubjectPublicKeyInfo verifies: Ed25519 for the
 * RFC 8410 form, RSA-PSS-SHA512 for an RSA key of 2048 to 4096 bits; 0 for
 * anything else. */
static uint16_t wasmos_app_key_alg(const uint8_t* der, uint32_t der_len) {
    if (der_len == sizeof(k_ed25519_spki_prefix) + 32u &&
        memcmp(der, k_ed25519_spki_prefix, sizeof(k_ed25519_spki_prefix)) == 0) {
        return WASMOS_APP_SIG_ALG_ED25519;
    }
    if (!wasmos_app_is_rsa_spki(der, der_len)) {
        return 0;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    uint16_t alg = 0;
    if (mbedtls_pk_parse_public_key(&pk, der, der_len) == 0 &&
        mbedtls_pk_get_type(&pk) == MBEDTLS_PK_RSA) {
        size_t bits = mbedtls_pk_get_bitlen(&pk);
        if (bits >= 2048u && bits <= 4096u) {
            alg = WASMOS_APP_SIG_ALG_RSA_PSS_SHA512;
        }
    }
    mbedtls_pk_free(&pk);
    return alg;
}

int wasmos_app_trust_register(const uint8_t* der, uint32_t der_len) {
    if (!der || der_len == 0u || der_len > WASMOS_APP_MAX_KEY_DER) {
        return WASMOS_ERR_KERNEL_KEY_UNSUPPORTED;
    }
    uint16_t alg = wasmos_app_key_alg(der, der_len);
    if (alg == 0u) {
        return WASMOS_ERR_KERNEL_KEY_UNSUPPORTED;
    }
    uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN];
    wasmos_app_key_id(der, der_len, id);
    /* The system key is compiled in and stays the only key that grants
     * privilege: registering it changes nothing, and says so. */
    uint8_t system_id[WASMOS_APP_SIG_KEY_ID_LEN];
    wasmos_app_system_key_id(system_id);
    if (memcmp(id, system_id, WASMOS_APP_SIG_KEY_ID_LEN) == 0) {
        return WASMOS_ERR_KERNEL_SYSTEM_KEY;
    }
    int rc = WASMOS_OK;
    ksync_spinlock_lock(&g_trusted_keys_lock);
    uint32_t i = 0;
    while (i < g_trusted_key_count &&
           memcmp(g_trusted_keys[i].id, id, WASMOS_APP_SIG_KEY_ID_LEN) != 0) {
        ++i;
    }
    if (i == g_trusted_key_count) {
        if (g_trusted_key_count == WASMOS_APP_MAX_TRUSTED_KEYS) {
            rc = WASMOS_ERR_KERNEL_KEYRING_FULL;
        } else {
            memcpy(g_trusted_keys[i].id, id, WASMOS_APP_SIG_KEY_ID_LEN);
            g_trusted_keys[i].alg = alg;
            g_trusted_keys[i].der_len = (uint16_t)der_len;
            memcpy(g_trusted_keys[i].der, der, der_len);
            g_trusted_key_count++;
        }
    }
    ksync_spinlock_unlock(&g_trusted_keys_lock);
    return rc;
}

/* The allowlist: SHA-512 digests of packages allowed to start although no trusted
 * key verifies their signature. Read at every spawn of such a package and written
 * only at registration, both under g_allowed_lock. */
static uint8_t g_allowed[WASMOS_APP_MAX_ALLOWED][WASMOS_APP_PACKAGE_HASH_LEN];
static uint32_t g_allowed_count;
static ksync_spinlock_t g_allowed_lock; /* zero storage is unlocked; no init */

int wasmos_app_allow_register(const uint8_t* hash, uint32_t len) {
    if (!hash || len != WASMOS_APP_PACKAGE_HASH_LEN) {
        return WASMOS_ERR_KERNEL_BAD_HASH;
    }
    int rc = WASMOS_OK;
    ksync_spinlock_lock(&g_allowed_lock);
    uint32_t i = 0;
    while (i < g_allowed_count && memcmp(g_allowed[i], hash, WASMOS_APP_PACKAGE_HASH_LEN) != 0) {
        ++i;
    }
    if (i == g_allowed_count) {
        if (g_allowed_count == WASMOS_APP_MAX_ALLOWED) {
            rc = WASMOS_ERR_KERNEL_ALLOWLIST_FULL;
        } else {
            memcpy(g_allowed[i], hash, WASMOS_APP_PACKAGE_HASH_LEN);
            g_allowed_count++;
        }
    }
    ksync_spinlock_unlock(&g_allowed_lock);
    return rc;
}

int wasmos_app_allow_unregister(const uint8_t* hash, uint32_t len) {
    if (!hash || len != WASMOS_APP_PACKAGE_HASH_LEN) {
        return WASMOS_ERR_KERNEL_BAD_HASH;
    }
    int rc = WASMOS_ERR_KERNEL_NOT_REGISTERED;
    ksync_spinlock_lock(&g_allowed_lock);
    for (uint32_t i = 0; i < g_allowed_count; ++i) {
        if (memcmp(g_allowed[i], hash, WASMOS_APP_PACKAGE_HASH_LEN) == 0) {
            /* Order carries no meaning: the last entry fills the gap. */
            g_allowed_count--;
            memcpy(g_allowed[i], g_allowed[g_allowed_count], WASMOS_APP_PACKAGE_HASH_LEN);
            rc = WASMOS_OK;
            break;
        }
    }
    ksync_spinlock_unlock(&g_allowed_lock);
    return rc;
}

int wasmos_app_trust_unregister(const uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    if (!id) {
        return WASMOS_ERR_KERNEL_BAD_KEY_ID;
    }
    uint8_t system_id[WASMOS_APP_SIG_KEY_ID_LEN];
    wasmos_app_system_key_id(system_id);
    if (memcmp(id, system_id, WASMOS_APP_SIG_KEY_ID_LEN) == 0) {
        return WASMOS_ERR_KERNEL_SYSTEM_KEY;
    }
    int rc = WASMOS_ERR_KERNEL_NOT_REGISTERED;
    ksync_spinlock_lock(&g_trusted_keys_lock);
    for (uint32_t i = 0; i < g_trusted_key_count; ++i) {
        if (memcmp(g_trusted_keys[i].id, id, WASMOS_APP_SIG_KEY_ID_LEN) == 0) {
            g_trusted_key_count--;
            if (i != g_trusted_key_count) {
                g_trusted_keys[i] = g_trusted_keys[g_trusted_key_count];
            }
            rc = WASMOS_OK;
            break;
        }
    }
    ksync_spinlock_unlock(&g_trusted_keys_lock);
    return rc;
}

/* 1 when the SHA-512 digest of the whole package is on the allowlist. Hashes only
 * when the list holds something. */
static int wasmos_app_allowed(const wasmos_app_desc_t* desc) {
    ksync_spinlock_lock(&g_allowed_lock);
    uint32_t count = g_allowed_count;
    ksync_spinlock_unlock(&g_allowed_lock);
    uint8_t digest[WASMOS_APP_PACKAGE_HASH_LEN];
    if (count == 0u || mbedtls_sha512(desc->blob, desc->blob_size, digest, 0) != 0) {
        return 0;
    }
    int found = 0;
    ksync_spinlock_lock(&g_allowed_lock);
    for (uint32_t i = 0; i < g_allowed_count && !found; ++i) {
        found = memcmp(g_allowed[i], digest, sizeof(digest)) == 0;
    }
    ksync_spinlock_unlock(&g_allowed_lock);
    return found;
}

int wasmos_app_keyring_authorized(uint32_t context_id) {
    return capability_has(context_id, CAP_KEYRING_REGISTER) ? 1 : 0;
}

/* One of the operations behind a keyring_* host call. */
typedef int (*wasmos_app_keyring_op_t)(const uint8_t* bytes, uint32_t len);

/* What every keyring_* host call does before its operation: authorization first,
 * so a caller without keyring.register learns nothing about its arguments; then
 * the length, which must lie in [min, max] (`bad_len` otherwise, also for NULL
 * `bytes`); then a copy, so the caller cannot change the bytes meanwhile. */
static int wasmos_app_keyring_as(uint32_t context_id, const uint8_t* bytes, uint32_t len,
                                 uint32_t min, uint32_t max, int bad_len,
                                 wasmos_app_keyring_op_t op) {
    if (!wasmos_app_keyring_authorized(context_id)) {
        return WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    }
    uint8_t copy[WASMOS_APP_MAX_KEY_DER];
    if (!bytes || len < min || len > max || len > sizeof(copy)) {
        return bad_len;
    }
    memcpy(copy, bytes, len);
    return op(copy, len);
}

static int wasmos_app_trust_unregister_op(const uint8_t* id, uint32_t len) {
    (void)len;
    return wasmos_app_trust_unregister(id);
}

int wasmos_app_trust_register_as(uint32_t context_id, const uint8_t* der, uint32_t der_len) {
    return wasmos_app_keyring_as(context_id,
                                 der,
                                 der_len,
                                 1u,
                                 WASMOS_APP_MAX_KEY_DER,
                                 WASMOS_ERR_KERNEL_KEY_UNSUPPORTED,
                                 wasmos_app_trust_register);
}

int wasmos_app_trust_unregister_as(uint32_t context_id, const uint8_t* id, uint32_t len) {
    return wasmos_app_keyring_as(context_id,
                                 id,
                                 len,
                                 WASMOS_APP_SIG_KEY_ID_LEN,
                                 WASMOS_APP_SIG_KEY_ID_LEN,
                                 WASMOS_ERR_KERNEL_BAD_KEY_ID,
                                 wasmos_app_trust_unregister_op);
}

int wasmos_app_allow_register_as(uint32_t context_id, const uint8_t* hash, uint32_t len) {
    return wasmos_app_keyring_as(context_id,
                                 hash,
                                 len,
                                 WASMOS_APP_PACKAGE_HASH_LEN,
                                 WASMOS_APP_PACKAGE_HASH_LEN,
                                 WASMOS_ERR_KERNEL_BAD_HASH,
                                 wasmos_app_allow_register);
}

int wasmos_app_allow_unregister_as(uint32_t context_id, const uint8_t* hash, uint32_t len) {
    return wasmos_app_keyring_as(context_id,
                                 hash,
                                 len,
                                 WASMOS_APP_PACKAGE_HASH_LEN,
                                 WASMOS_APP_PACKAGE_HASH_LEN,
                                 WASMOS_ERR_KERNEL_BAD_HASH,
                                 wasmos_app_allow_unregister);
}

/* The registered key with id `id`, copied out (its algorithm, DER and length):
 * 1 when there is one. */
static int wasmos_app_registered_key(const uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN], uint16_t* alg,
                                     uint8_t der[WASMOS_APP_MAX_KEY_DER], uint32_t* der_len) {
    int found = 0;
    ksync_spinlock_lock(&g_trusted_keys_lock);
    for (uint32_t i = 0; i < g_trusted_key_count; ++i) {
        if (memcmp(g_trusted_keys[i].id, id, WASMOS_APP_SIG_KEY_ID_LEN) == 0) {
            *alg = g_trusted_keys[i].alg;
            *der_len = g_trusted_keys[i].der_len;
            memcpy(der, g_trusted_keys[i].der, g_trusted_keys[i].der_len);
            found = 1;
            break;
        }
    }
    ksync_spinlock_unlock(&g_trusted_keys_lock);
    return found;
}

void wasmos_app_system_key_id(uint8_t id[WASMOS_APP_SIG_KEY_ID_LEN]) {
    uint8_t der[sizeof(k_ed25519_spki_prefix) + 32u];
    uint8_t hash[32];
    memcpy(der, k_ed25519_spki_prefix, sizeof(k_ed25519_spki_prefix));
    memcpy(der + sizeof(k_ed25519_spki_prefix), wasmos_image_signing_pubkey, 32u);
    crypto_blake2b(hash, sizeof(hash), der, sizeof(der));
    memcpy(id, hash, WASMOS_APP_SIG_KEY_ID_LEN);
}

/* 1 when the Ed25519 signature `sig` names verifies against `pubkey`. */
static int wasmos_sig_ed25519_verifies(const wasmos_sig_view_t* sig, const uint8_t* pubkey) {
    return crypto_ed25519_check(sig->signature, pubkey, sig->signed_bytes, sig->signed_size) == 0;
}

/* 1 when the RSASSA-PSS signature `sig` names (SHA-512 as hash and MGF1, any
 * salt length) over the SHA-512 digest of its signed bytes verifies against
 * the RSA key with DER SubjectPublicKeyInfo `der`. */
static int wasmos_sig_rsa_pss_verifies(const wasmos_sig_view_t* sig, const uint8_t* der,
                                       uint32_t der_len) {
    uint8_t digest[64];
    if (mbedtls_sha512(sig->signed_bytes, sig->signed_size, digest, 0) != 0) {
        return 0;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int ok = 0;
    if (mbedtls_pk_parse_public_key(&pk, der, der_len) == 0) {
        mbedtls_pk_rsassa_pss_options opts = {
            .mgf1_hash_id = MBEDTLS_MD_SHA512,
            .expected_salt_len = MBEDTLS_RSA_SALT_LEN_ANY,
        };
        ok = mbedtls_pk_verify_ext(MBEDTLS_PK_RSASSA_PSS,
                                   &opts,
                                   &pk,
                                   MBEDTLS_MD_SHA512,
                                   digest,
                                   sizeof(digest),
                                   sig->signature,
                                   sig->signature_len) == 0;
    }
    mbedtls_pk_free(&pk);
    return ok;
}

/* The verify core of packages and signed files: SYSTEM when the record names
 * the system key and its Ed25519 signature verifies, PUBLISHER when it names a
 * key the keyring registered for its algorithm and verifies against that key
 * alone, INVALID otherwise (an unknown key, an algorithm the key is not for, a
 * signature that does not verify). The allowlist is not consulted. */
static uint32_t wasmos_sig_verify(const wasmos_sig_view_t* sig) {
    uint8_t system_id[WASMOS_APP_SIG_KEY_ID_LEN];
    wasmos_app_system_key_id(system_id);
    if (sig->alg == WASMOS_APP_SIG_ALG_ED25519 &&
        memcmp(sig->key_id, system_id, WASMOS_APP_SIG_KEY_ID_LEN) == 0) {
        return wasmos_sig_ed25519_verifies(sig, wasmos_image_signing_pubkey)
                   ? WASMOS_APP_TRUST_SYSTEM
                   : WASMOS_APP_TRUST_INVALID;
    }
    /* A key the keyring registered: a publisher's, the build's app key included.
     * Verified outside the lock against the copy of the key as registered, and
     * only with the algorithm the key is for. */
    uint8_t der[WASMOS_APP_MAX_KEY_DER];
    uint16_t alg = 0;
    uint32_t der_len = 0;
    if (!wasmos_app_registered_key(sig->key_id, &alg, der, &der_len) || alg != sig->alg) {
        return WASMOS_APP_TRUST_INVALID;
    }
    int ok = alg == WASMOS_APP_SIG_ALG_ED25519
                 ? wasmos_sig_ed25519_verifies(sig, der + sizeof(k_ed25519_spki_prefix))
                 : wasmos_sig_rsa_pss_verifies(sig, der, der_len);
    return ok ? WASMOS_APP_TRUST_PUBLISHER : WASMOS_APP_TRUST_INVALID;
}

/* wasmos_app_trust without the allowlist: SYSTEM, PUBLISHER, UNSIGNED or INVALID. */
static uint32_t wasmos_app_verify(const wasmos_app_desc_t* desc) {
    if (!desc || !desc->signature || !desc->blob || desc->signed_size == 0u) {
        return WASMOS_APP_TRUST_UNSIGNED;
    }
    wasmos_sig_view_t sig;
    sig.signed_bytes = desc->blob;
    sig.signed_size = desc->signed_size;
    sig.signature = desc->signature;
    sig.signature_len = desc->signature_len;
    sig.alg = desc->signature_alg;
    memcpy(sig.key_id, desc->signature_key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    return wasmos_sig_verify(&sig);
}

int wasmos_signed_file_verify(const uint8_t* blob, uint32_t blob_size, uint32_t kind,
                              wasmos_signed_file_view_t* out) {
    wasmos_signed_file_header_t hdr;
    if (!blob || !out || blob_size < sizeof(hdr)) {
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT;
    }
    memcpy(&hdr, blob, sizeof(hdr));
    if (memcmp(hdr.magic, WASMOS_SIGNED_FILE_MAGIC, WASMOS_SIGNED_FILE_MAGIC_LEN) != 0 ||
        hdr.version != WASMOS_SIGNED_FILE_VERSION || hdr.header_size != sizeof(hdr) ||
        hdr.kind != kind || hdr.payload_size > WASMOS_SIGNED_FILE_MAX_PAYLOAD ||
        (uint64_t)hdr.header_size + hdr.payload_size + hdr.signature_size != (uint64_t)blob_size) {
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT;
    }
    const uint32_t signed_size = hdr.header_size + hdr.payload_size;
    memset(out, 0, sizeof(*out));
    out->payload = blob + hdr.header_size;
    out->payload_size = hdr.payload_size;
    if (hdr.signature_size == 0u) {
        out->trust = WASMOS_APP_TRUST_UNSIGNED;
        return 0;
    }
    wasmos_sig_view_t sig;
    if (wasmos_sig_record_parse(blob, signed_size, hdr.signature_size, &sig) != 0) {
        return WASMOS_ERR_PROC_PM_SIGNED_FILE_BAD_FORMAT;
    }
    memcpy(out->key_id, sig.key_id, WASMOS_APP_SIG_KEY_ID_LEN);
    out->trust = wasmos_sig_verify(&sig);
    return 0;
}

uint32_t wasmos_app_trust(const wasmos_app_desc_t* desc) {
    uint32_t trust = wasmos_app_verify(desc);
    if (trust == WASMOS_APP_TRUST_INVALID && wasmos_app_allowed(desc)) {
        return WASMOS_APP_TRUST_ALLOWED;
    }
    return trust;
}

/* Logs `reason` followed by the package's name, which ends the line, and
 * returns `code`: a refusal as admission and start both make it. */
static int wasmos_app_refuse(const wasmos_app_desc_t* desc, const char* reason, int code) {
    char name[64];
    if (str_copy_bytes(name, sizeof(name), desc->name, desc->name_len) != 0) {
        name[0] = '?';
        name[1] = '\0';
    }
    klog_printf("[wasmos-app] refused, %s: %s\n", reason, name);
    return code;
}

/* The refusals admission and start both make for a package at `trust`:
 * WASMOS_ERR_PROC_SPAWN_UNTRUSTED for a signature no trusted key verifies
 * (INVALID); WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM for a native image built for
 * the ring-0 loader (wasmos_app_native_privilege) that the system key did not
 * sign, since that loader runs it in kernel mode. A native image built for the
 * ring-3 loader runs at any admitted trust (docs/architecture/
 * 11-ring3-isolation-and-separation.md). Each is logged with the package's name;
 * 0 for any other package.
 * TODO(#175): the ring-0 native loader still runs images in kernel mode, so
 * this trust check stays until P6 removes that loader. */
static int wasmos_app_refuse_untrusted(const wasmos_app_desc_t* desc, uint32_t trust) {
    if (trust == WASMOS_APP_TRUST_INVALID) {
        return wasmos_app_refuse(
            desc, "signed but verified by no trusted key", WASMOS_ERR_PROC_SPAWN_UNTRUSTED);
    }
    if ((desc->flags & WASMOS_APP_FLAG_NATIVE) != 0u &&
        wasmos_app_native_privilege(desc->native_abi) == WASMOS_APP_NATIVE_RING0 &&
        trust != WASMOS_APP_TRUST_SYSTEM) {
        return wasmos_app_refuse(desc,
                                 "a ring-0 native image not signed with the system key",
                                 WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM);
    }
    return 0;
}

int wasmos_app_admit(const wasmos_app_desc_t* desc, uint32_t* out_trust) {
    uint32_t trust = wasmos_app_trust(desc);
    if (out_trust) {
        *out_trust = trust;
    }
    return wasmos_app_refuse_untrusted(desc, trust);
}

/* Copies up to `cap - 1` bytes of an untrusted name into `dst` for a log line,
 * with every byte outside printable ASCII replaced by '?', NUL-terminated. */
static void wasmos_app_log_name(char* dst, uint32_t cap, const uint8_t* src, uint32_t len) {
    uint32_t n = len < cap - 1u ? len : cap - 1u;
    for (uint32_t i = 0; i < n; ++i) {
        dst[i] = src[i] >= 0x20u && src[i] < 0x7Fu ? (char)src[i] : '?';
    }
    dst[n] = '\0';
}

int32_t wasmos_app_check_imports(const wasmos_app_desc_t* desc) {
    wasmos_app_subsystem_info_t subsystem;
    if (!desc || wasmos_app_resolve_subsystem(desc, &subsystem) != 0 || !subsystem.ops ||
        !subsystem.ops->import_known || !subsystem.uses_wasm_payload) {
        return 0;
    }
    /* A link set's main module: its imports are judged over the whole link
     * set, by wasmos_app_check_link_set once its libraries are read. One whose
     * NEEDED list is empty is a link set of the main module alone, loaded as
     * every link set is (wasm_driver_start). */
    dylink_module_t payload;
    if (dylink_module_parse(desc->wasm_bytes, desc->wasm_size, &payload) == 0 &&
        payload.has_dylink) {
        return 0;
    }
    wasm_import_ref_t unknown;
    if (wasm_imports_find_unknown(
            desc->wasm_bytes, desc->wasm_size, subsystem.ops->import_known, &unknown) !=
        WASM_IMPORTS_UNKNOWN) {
        return 0;
    }
    char module[32];
    char field[48];
    char name[64];
    wasmos_app_log_name(module, sizeof(module), unknown.module, unknown.module_len);
    wasmos_app_log_name(field, sizeof(field), unknown.name, unknown.name_len);
    wasmos_app_log_name(name, sizeof(name), desc->name, desc->name_len);
    klog_printf("[wasmos-app] refused, imports a host call this kernel does not provide "
                "(%s.%s): %s\n",
                module,
                field,
                name);
    return WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL;
}

/* Logs a link-set refusal: the member by name (the main package's name for
 * member 0, else its soname), why, and the import concerned when there is one. */
static void wasmos_app_log_link_refusal(const wasmos_app_desc_t* desc,
                                        const wasmos_app_library_t* libs, uint32_t member,
                                        const dylink_import_t* imp, int32_t code) {
    char who[64];
    if (member == 0u) {
        wasmos_app_log_name(who, sizeof(who), desc->name, desc->name_len);
    } else {
        wasmos_app_log_name(
            who, sizeof(who), libs[member - 1u].soname, libs[member - 1u].soname_len);
    }
    klog_printf("[wasmos-app] refused, link set member %s: %s",
                who,
                wasmos_strerror((wasmos_error_code_t)code));
    if (imp) {
        char module[32];
        char field[48];
        wasmos_app_log_name(module, sizeof(module), imp->module.bytes, imp->module.len);
        wasmos_app_log_name(field, sizeof(field), imp->name.bytes, imp->name.len);
        klog_printf(" (%s.%s)", module, field);
    }
    klog_write("\n");
}

/* Whether library `lib`, whose facade imports from WASMOS_NLIB_IMPORT_MODULE,
 * carries a native payload this kernel runs for the library's trust
 * (wasmos_app_native_select) that validates as an image (native_lib_parse).
 * Returns 0, WASMOS_ERR_DL_NATIVE_ABSENT or WASMOS_ERR_DL_NATIVE_IMAGE. The
 * loader checks each imported function against the payload's exports. */
static int32_t wasmos_app_check_native(const wasmos_app_library_t* lib) {
    wasmos_app_desc_t desc;
    const uint8_t* bytes = 0;
    uint32_t size = 0;
    native_lib_image_t image;
    if (wasmos_app_parse(lib->blob, lib->blob_size, &desc) != 0 ||
        wasmos_app_native_select(&desc, lib->trust, ARCH_ELF_MACHINE, &bytes, &size) !=
            WASMOS_APP_NATIVE_SELECTED) {
        return WASMOS_ERR_DL_NATIVE_ABSENT;
    }
    return native_lib_parse(bytes, size, ARCH_ELF_MACHINE, &image);
}

int32_t wasmos_app_check_link_set(const wasmos_app_desc_t* desc, const wasmos_app_library_t* libs,
                                  uint32_t lib_count) {
    wasmos_app_subsystem_info_t subsystem;
    if (!desc || (lib_count != 0u && !libs) || lib_count > 0xFFFFu) {
        return WASMOS_ERR_DL_BAD_FORMAT;
    }
    if (wasmos_app_resolve_subsystem(desc, &subsystem) != 0 || !subsystem.ops ||
        !subsystem.ops->import_known) {
        return WASMOS_ERR_PROC_SPAWN_UNKNOWN_HOSTCALL;
    }
    uint32_t count = lib_count + 1u;
    dylink_module_t* modules = (dylink_module_t*)kmem_alloc(sizeof(dylink_module_t) * count);
    dylink_member_t* members = (dylink_member_t*)kmem_alloc(sizeof(dylink_member_t) * count);
    uint32_t* order = (uint32_t*)kmem_alloc(sizeof(uint32_t) * count);
    int32_t rc = 0;
    if (!modules || !members || !order) {
        rc = WASMOS_ERR_DL_LAYOUT;
        goto out;
    }
    memset(members, 0, sizeof(dylink_member_t) * count);
    for (uint32_t i = 0; i < count && rc == 0; ++i) {
        const uint8_t* wasm = desc->wasm_bytes;
        uint32_t size = desc->wasm_size;
        if (i > 0u) {
            wasmos_app_desc_t lib;
            if (wasmos_app_parse(libs[i - 1u].blob, libs[i - 1u].blob_size, &lib) != 0) {
                rc = WASMOS_ERR_DL_BAD_FORMAT;
            } else if ((lib.flags & WASMOS_APP_FLAG_LIBRARY) == 0u) {
                rc = WASMOS_ERR_DL_NOT_LIBRARY;
            }
            wasm = lib.wasm_bytes;
            size = lib.wasm_size;
            members[i].soname.bytes = libs[i - 1u].soname;
            members[i].soname.len = libs[i - 1u].soname_len;
        }
        if (rc == 0) {
            rc = dylink_module_parse(wasm, size, &modules[i]);
        }
        members[i].module = &modules[i];
        if (rc != 0) {
            wasmos_app_log_link_refusal(desc, libs, i, 0, rc);
        }
    }
    if (rc == 0) {
        rc = dylink_check_roles(members, count);
        if (rc == 0) {
            rc = dylink_plan_init_order(members, count, order);
        }
        if (rc != 0) {
            wasmos_app_log_link_refusal(desc, libs, 0, 0, rc);
        }
    }
    for (uint32_t i = 0; i < count && rc == 0; ++i) {
        dylink_iter_t it;
        dylink_import_t imp;
        memset(&it, 0, sizeof(it));
        while (rc == 0 && dylink_import_next(&modules[i], &it, &imp)) {
            dylink_binding_t binding;
            rc = dylink_resolve(
                members, count, i, &imp, 0u, 0u, subsystem.ops->import_known, &binding);
            if (rc == 0 && binding.kind == DYLINK_BIND_NATIVE) {
                rc = wasmos_app_check_native(&libs[i - 1u]);
            }
            if (rc != 0) {
                wasmos_app_log_link_refusal(desc, libs, i, &imp, rc);
            }
        }
    }
out:
    kmem_free(order);
    kmem_free(members);
    kmem_free(modules);
    return rc;
}

int wasmos_app_signature_valid(const wasmos_app_desc_t* desc) {
    return wasmos_app_trust(desc) == WASMOS_APP_TRUST_SYSTEM;
}

/* Brings a parsed package up as a live instance owned by owner_context_id:
 * copies its name and entry export into the instance, grants every requested
 * capability, resolves the subsystem, and calls that subsystem's start hook.  The
 * dependency table is data for a supervisor and is not consulted here.  The entry export is NOT
 * invoked; wasmos_app_call_entry does that.
 *
 * The capability granter must have been installed with
 * wasmos_app_set_policy_hooks whenever the package requests a capability.
 *
 * init_argv supplies up to FOUR entry arguments and is read as four words
 * regardless of init_argc; a NULL init_argv is read as four zeros.  init_argc is
 * stored verbatim and passed on to the subsystem.
 *
 * desc is borrowed and, since it points into the package blob, that blob must
 * stay mapped through the call.
 *
 * `trust` is wasmos_app_admit's decision for the same bytes; it is not computed
 * again.
 *
 * Returns 0 with the instance marked active, or a negative packed code, which
 * the process manager makes the exit status of a START_FAILED process:
 * WASMOS_INVAL for a NULL instance or desc, a zero owner context, or libraries
 * counted but not given; WASMOS_ERR_APP_START_BAD_NAME for a name or entry that
 * does not fit; WASMOS_ERR_PROC_SPAWN_UNTRUSTED for an INVALID trust;
 * WASMOS_ERR_PROC_SPAWN_RING0_NOT_SYSTEM for a ring-0 native image below SYSTEM
 * trust;
 * WASMOS_ERR_APP_START_CAP_GRANT for a capability not granted;
 * WASMOS_ERR_APP_START_NO_SUBSYSTEM for a subsystem that does not resolve to an
 * in-kernel one; for a link set WASMOS_NOMEM or WASMOS_ERR_DL_NOT_LIBRARY; else
 * the start hook's own code (wasm_driver_start, native_driver_start).  On
 * failure the instance is left inactive, but capabilities already granted to the
 * context are NOT withdrawn. */
int wasmos_app_start(wasmos_app_instance_t* instance, const wasmos_app_desc_t* desc,
                     uint32_t owner_context_id, uint32_t requester_cap_mask, uint32_t trust,
                     const uint32_t* init_argv, uint32_t init_argc,
                     const wasmos_app_library_t* libs, uint32_t lib_count) {
    if (!instance || !desc || owner_context_id == 0 || (lib_count != 0u && !libs)) {
        return WASMOS_INVAL;
    }
    if (str_copy_bytes(instance->name, sizeof(instance->name), desc->name, desc->name_len) != 0 ||
        str_copy_bytes(instance->entry, sizeof(instance->entry), desc->entry, desc->entry_len) !=
            0) {
        klog_write("[wasmos-app] invalid name or entry\n");
        return WASMOS_ERR_APP_START_BAD_NAME;
    }

    /* `trust` is admission's decision for these bytes (wasmos_app_admit); a
     * package admission refuses at that trust is refused here the same way. */
    int untrusted = wasmos_app_refuse_untrusted(desc, trust);
    if (untrusted != 0) {
        return untrusted;
    }
    if (trust == WASMOS_APP_TRUST_ALLOWED) {
        klog_printf("[wasmos-app] started anyway, verified by no trusted key but allowed: %s\n",
                    instance->name);
    }

    wasmos_app_grant_ctx_t grant_ctx = {
        .image_trust = (uint8_t)trust,
        .requester_cap_mask = requester_cap_mask,
        .image_name = desc->name,
        .image_name_len = desc->name_len,
    };
    uint32_t cap_at = 0;
    wasmos_app_cap_request_t cap;
    while (wasmos_app_cap_next(desc, &cap_at, &cap)) {
        if (!g_capability_granter) {
            klog_write("[wasmos-app] capability granter missing\n");
            return WASMOS_ERR_APP_START_CAP_GRANT;
        }
        if (g_capability_granter(owner_context_id, cap.name, cap.name_len, cap.flags, &grant_ctx) !=
            0) {
            klog_write("[wasmos-app] capability grant failed\n");
            return WASMOS_ERR_APP_START_CAP_GRANT;
        }
    }

    wasmos_app_subsystem_info_t subsystem_info;
    wasmos_app_start_params_t params;
    if (wasmos_app_resolve_subsystem(desc, &subsystem_info) != 0) {
        klog_write("[wasmos-app] subsystem resolve failed\n");
        return WASMOS_ERR_APP_START_NO_SUBSYSTEM;
    }
    instance->ops = subsystem_info.ops;
    if (subsystem_info.kind != WASMOS_SUBSYSTEM_HANDLER_BUILTIN) {
        /* TODO: Route broker-backed subsystems through IPC once the first
         * userland subsystem broker lands. */
        klog_write("[wasmos-app] broker-backed subsystem start not implemented\n");
        instance->ops = 0;
        return WASMOS_ERR_APP_START_NO_SUBSYSTEM;
    }
    if (!instance->ops || !instance->ops->start) {
        klog_write("[wasmos-app] subsystem ops missing\n");
        instance->ops = 0;
        return WASMOS_ERR_APP_START_NO_SUBSYSTEM;
    }

    params.name = instance->name;
    params.module_bytes = desc->wasm_bytes;
    params.module_size = desc->wasm_size;
    params.compiled_status = wasmos_app_aot_select(desc,
                                                   trust,
                                                   ARCH_ELF_MACHINE,
                                                   wasm_driver_cpu_features(),
                                                   &params.compiled_bytes,
                                                   &params.compiled_size);
    params.entry_export = 0;
    params.entry_argc = 0;
    params.entry_argv = 0;
    params.stack_size = desc->stack_pages_hint ? desc->stack_pages_hint * 4096u : 64u * 1024u;
    params.heap_size = desc->heap_pages_hint ? desc->heap_pages_hint * 4096u : 64u * 1024u;
    params.native_abi = desc->native_abi;

    if (init_argc > 4) {
        init_argc = 4;
    }
    instance->entry_argc = init_argc;
    for (uint32_t i = 0; i < 4; ++i) {
        instance->entry_argv[i] = init_argv ? init_argv[i] : 0;
    }
    params.entry_export = instance->entry;
    params.entry_argc = instance->entry_argc;
    params.entry_argv = instance->entry_argv;
    params.libraries = 0;
    params.library_count = 0;

    wasmos_app_start_library_t* start_libs = 0;
    if (lib_count != 0u) {
        start_libs =
            (wasmos_app_start_library_t*)kmem_alloc(sizeof(wasmos_app_start_library_t) * lib_count);
        if (!start_libs) {
            klog_write("[wasmos-app] start failed: no memory for the link set\n");
            instance->ops = 0;
            return WASMOS_NOMEM;
        }
        for (uint32_t i = 0; i < lib_count; ++i) {
            wasmos_app_desc_t lib;
            if (wasmos_app_parse(libs[i].blob, libs[i].blob_size, &lib) != 0 ||
                (lib.flags & WASMOS_APP_FLAG_LIBRARY) == 0u) {
                klog_write("[wasmos-app] start failed: a library package does not parse\n");
                kmem_free(start_libs);
                instance->ops = 0;
                return WASMOS_ERR_DL_NOT_LIBRARY;
            }
            start_libs[i].soname = libs[i].soname;
            start_libs[i].soname_len = libs[i].soname_len;
            start_libs[i].module_bytes = lib.wasm_bytes;
            start_libs[i].module_size = lib.wasm_size;
            start_libs[i].compiled_status = wasmos_app_aot_select(&lib,
                                                                  libs[i].trust,
                                                                  ARCH_ELF_MACHINE,
                                                                  wasm_driver_cpu_features(),
                                                                  &start_libs[i].compiled_bytes,
                                                                  &start_libs[i].compiled_size);
            start_libs[i].native_status = wasmos_app_native_select(&lib,
                                                                   libs[i].trust,
                                                                   ARCH_ELF_MACHINE,
                                                                   &start_libs[i].native_bytes,
                                                                   &start_libs[i].native_size);
        }
        params.libraries = start_libs;
        params.library_count = lib_count;
    }

    int start_rc = instance->ops->start(&instance->runtime, &params, owner_context_id, desc->flags);
    kmem_free(start_libs);
    if (start_rc != 0) {
        klog_write("[wasmos-app] start failed\n");
        instance->ops = 0;
        return start_rc;
    }

    instance->flags = desc->flags;
    instance->owner_context_id = owner_context_id;
    instance->active = 1;
    return 0;
}

/* Stops the instance through its subsystem's stop hook and clears the fields
 * that make it live, so a later wasmos_app_call_entry refuses.
 *
 * Idempotent for an inactive or NULL instance.  The resolved endpoints are
 * forgotten but not destroyed, and granted capabilities are not withdrawn: both
 * belong to the owning context, which is torn down separately. */
void wasmos_app_stop(wasmos_app_instance_t* instance) {
    if (!instance || !instance->active) {
        return;
    }
    if (instance->ops && instance->ops->stop) {
        instance->ops->stop(&instance->runtime);
    }
    instance->ops = 0;
    instance->active = 0;
    instance->flags = 0;
    instance->owner_context_id = 0;
    instance->entry_argc = 0;
}

/* Installs the policy callback wasmos_app_start uses to satisfy a package's
 * capability requests.  It is global, so this is kernel-wide policy rather than
 * per-instance; passing 0 makes wasmos_app_start fail for any package that
 * requests a capability.  Set it before the first package is started. */
void wasmos_app_set_policy_hooks(wasmos_app_capability_granter_t capability_granter) {
    g_capability_granter = capability_granter;
}

uint32_t wasmos_app_boot_module_index(const boot_info_t* info, const char* name,
                                      uint32_t name_len) {
    if (!info || !name || name_len == 0 || !(info->flags & BOOT_INFO_FLAG_MODULES_PRESENT) ||
        !info->modules || info->module_entry_size < sizeof(boot_module_t)) {
        return 0xFFFFFFFFu;
    }
    const uint8_t* mods = (const uint8_t*)(uintptr_t)info->modules;
    for (uint32_t i = 0; i < info->module_count; ++i) {
        const boot_module_t* mod =
            (const boot_module_t*)(mods + (size_t)i * info->module_entry_size);
        if (mod->type != BOOT_MODULE_TYPE_WASMOS_APP || mod->base == 0 || mod->size == 0 ||
            mod->size > 0xFFFFFFFFULL) {
            continue;
        }
        wasmos_app_desc_t desc;
        if (wasmos_app_parse((const uint8_t*)(uintptr_t)mod->base, (uint32_t)mod->size, &desc) !=
            0) {
            continue;
        }
        if (desc.name_len == name_len && memcmp(desc.name, name, name_len) == 0) {
            return i;
        }
    }
    return 0xFFFFFFFFu;
}
