/* keyring - the system's trusted package-signing keys.
 *
 * The keys live as PEM "PUBLIC KEY" files in KEYRING_DIR: the build installs
 * the system key (system.pem) and its app key (apps.pem) there, and a publisher's
 * key is trusted by placing its PEM file beside them. At start the service lists
 * the directory, reads every *.pem file, and registers each Ed25519 or RSA key
 * with the kernel (keyring_register_key, which needs keyring.register; the
 * kernel accepts RSA moduli of 2048 to 4096 bits): a package signed
 * with one then starts as a publisher's (docs/architecture/10, "Signed
 * Packages"). It then reads the allowlist, KEYRING_DIR/allow.lst, and registers
 * each package digest on it (keyring_allow_package): a package whose signature
 * no trusted key verifies starts anyway when its digest is listed, from bytecode
 * with ipc.basic only. Only after that does it register its service name and
 * report ready, so `wait-svc keyring` in sysinit means the keys are in force.
 *
 * Before it registers its name it also reads the TLS CA bundle,
 * KEYRING_CA_BUNDLE, and decodes each CERTIFICATE block to DER into a store in
 * its own memory (wasmos_keyring_ca_store_t): a header, an offset/length
 * table, the DER. KEYRING_IPC_CA_ROOTS_REQ copies the store into a transfer
 * buffer the requesting process owns and lends WRITE for the request
 * (libtls.wlp's system trust load, docs/architecture/41-dynamic-libraries.md),
 * so each process holds its own copy and nothing is shared between them. A
 * read that fails for want of a resource is retried a few times, further
 * apart each time. The store is loaded once: a bundle changed later is read at
 * the next start. A bundle that is absent or holds no root that decodes leaves
 * no store, and the request answers WASMOS_ERR_KEYRING_NO_CA_ROOTS.
 *
 * Once ready it serves the KEYRING_IPC_* requests of the trust utility. LIST
 * describes what the keyring holds, from its own table of what it registered,
 * and needs no capability. ALLOW, ADD_KEY, REMOVE_KEY and DISALLOW need
 * keyring.admin: each is authorized, its payload copied and the change made in
 * the kernel as it arrives; the answer is deferred until the change is written
 * to KEYRING_DIR -- allow.lst rewritten from the table, a key's PEM file written
 * or deleted -- so an answered request survives a restart.
 *
 * Every filesystem and process-manager exchange is a future on the async
 * runtime's loop, never a blocking call. The directory listing is one future
 * per chunk: fs-manager writes it into a buffer the keyring lends it and
 * answers each FS_IPC_READDIR_REQ once, with where the next chunk starts. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "fcntl.h"
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/service_runtime_wasm.h"
#include "wasmos/startup.h"

#include "keyring_pem.h"

#define KEYRING_DIR "/boot/system/keys"
#define KEYRING_LISTING_MAX 2048u
#define KEYRING_PEM_MAX 4096
#define KEYRING_DER_MAX 1024u
#define KEYRING_NAME_MAX 64u
#define KEYRING_ALLOW_FILE KEYRING_DIR "/allow.lst"
/* The allowlist read at boot: as many lines as the kernel holds digests. */
#define KEYRING_ALLOW_MAX (64u * KEYRING_ALLOW_LINE_MAX)
/* One FS read of the allowlist. */
#define KEYRING_READ_CHUNK 4096u
/* The lines of allow.lst kept beside the table's (keyring_allow_kept). */
#define KEYRING_KEPT_MAX 2048u
/* Requests taken but not yet answered: a request beyond these is answered BUSY. */
#define KEYRING_QUEUE 4u
/* The keys and the allowed packages the keyring holds: as many as the kernel's
 * tables. */
#define KEYRING_MAX_KEYS 32u
#define KEYRING_MAX_ALLOWED 64u
/* The CA bundle the TLS CA roots come from, and the largest one read: the size
 * of the transfer buffer fs-manager reads it into. A bundle that fills it may
 * be cut short, and yields no root. */
#define KEYRING_CA_BUNDLE "/boot/system/net/certificates/ca-certs.pem"
#define KEYRING_CA_BUNDLE_MAX (1024u * 1024u)
/* Reads of the bundle that fail for want of a resource (keyring_ca_transient):
 * how many are made in all, and the pause before the first retry, doubled for
 * each one after it. */
#define KEYRING_CA_TRIES 5u
#define KEYRING_CA_RETRY_MS 50
/* With WASMOS_KEYRING_CA_READ_FAULTS (a test build) the answers to this many
 * first reads of the bundle are replaced with fs.CLIENT_INFLIGHT, so the retry
 * runs. */
#if KEYRING_CA_READ_FAULTS
#define KEYRING_CA_FAULTS 2u
#endif

typedef enum {
    KEYRING_START = 0,
    KEYRING_CHDIRING,
    KEYRING_LISTING,
    KEYRING_NEXT,
    KEYRING_OPENING,
    KEYRING_READING,
    KEYRING_CLOSING,
    KEYRING_ALLOW_OPENING,
    KEYRING_ALLOW_READING,
    KEYRING_ALLOW_CLOSING,
    KEYRING_CA_START,
    KEYRING_CA_READING,
    KEYRING_CA_WAITING,
    KEYRING_REGISTERING,
    KEYRING_READYING,
    KEYRING_IDLE,
    KEYRING_SAVE_OPENING,
    KEYRING_SAVE_WRITING,
    KEYRING_SAVE_CLOSING,
    KEYRING_SAVE_UNLINKING,
} keyring_state_t;

/* What a change does, and how it is written down. An addition is made in the
 * kernel when it is taken and undone there when it cannot be written; a removal
 * is written first and made in the kernel only once it is. A change is
 * therefore either in force and recorded, or neither. */
typedef enum {
    KEYRING_JOB_ADD_KEY = 0, /* write `data` to `path`; undone: withdraw the key */
    KEYRING_JOB_ALLOW,       /* rewrite allow.lst; undone: withdraw the digest */
    KEYRING_JOB_REMOVE_KEY,  /* delete `path`; then withdraw the key */
    KEYRING_JOB_DISALLOW,    /* rewrite allow.lst without it; then withdraw the digest */
} keyring_job_kind_t;

/* A change taken from a request, still to be written down and then answered. */
typedef struct {
    keyring_job_kind_t kind;
    int32_t source;
    int32_t request_id;
    int32_t len;                      /* bytes of `data` (ADD_KEY) */
    uint8_t what[KEYRING_DIGEST_LEN]; /* the key id (first 16 bytes) or the digest */
    char path[sizeof(KEYRING_DIR) + KEYRING_NAME_MAX];
    char data[KEYRING_PEM_MAX];
} keyring_job_t;

/* A key the keyring registered, and the file in KEYRING_DIR it came from. */
typedef struct {
    uint8_t id[KEYRING_KEY_ID_LEN];
    uint8_t rsa;
    uint8_t withdrawing; /* a removal is being written */
    char file[KEYRING_NAME_MAX];
} keyring_key_t;

/* A digest the keyring allowed, and the package path recorded with it ("" when
 * none was). */
typedef struct {
    uint8_t digest[KEYRING_DIGEST_LEN];
    uint8_t withdrawing; /* a removal is being written; left out of allow.lst */
    char path[KEYRING_ALLOW_PATH_MAX + 1u];
} keyring_allowed_t;

typedef struct {
    keyring_state_t state;
    int32_t fs_endpoint;
    int32_t fd;
    int32_t staged; /* transfer buffer of the CHDIR path or the service descriptor */
    uint32_t pos;   /* position in the listing */
    uint32_t listing_len;
    int listing_cut; /* the listing ran past KEYRING_LISTING_MAX */
    uint32_t trusted;
    int32_t pem_len;
    char name[KEYRING_NAME_MAX];
    char path[sizeof(KEYRING_DIR) + KEYRING_NAME_MAX];
    char listing[KEYRING_LISTING_MAX];
    char pem[KEYRING_PEM_MAX];
    uint8_t der[KEYRING_DER_MAX];
    char allow[KEYRING_ALLOW_MAX]; /* allow.lst as read at boot, or as written */
    uint32_t allow_len;
    keyring_key_t keys[KEYRING_MAX_KEYS];
    uint32_t key_count;
    keyring_allowed_t allowed[KEYRING_MAX_ALLOWED];
    uint32_t allowed_count;
    /* The lines of allow.lst the table does not hold, kept by every rewrite:
     * comments, unreadable lines, digests the kernel refused. */
    char kept[KEYRING_KEPT_MAX];
    uint32_t kept_len;
    /* The system key, when its PEM file is in KEYRING_DIR: listed, never
     * withdrawn, and not in `keys` (the kernel holds it compiled in). */
    int have_system;
    uint8_t system_id[KEYRING_KEY_ID_LEN];
    char system_file[KEYRING_NAME_MAX];
    const char* save_data; /* what the head job writes */
    int32_t save_len;
    keyring_job_t jobs[KEYRING_QUEUE];
    uint32_t job_head;
    uint32_t job_count;
    int32_t written;    /* bytes of the job at the head written so far */
    int32_t job_status; /* the head job's answer once written: 0 or PERSIST */
    int idle_armed;
    wasmos_sys_wasm_fs_request_t chdir;
    wasmos_sys_wasm_fs_operation_t op;
    wasmos_sys_wasm_ipc_future_t ipc;
    wasmos_future_t* pending;
    /* The READDIR of KEYRING_DIR in flight, and the buffer the listing comes
     * back in, held across its chunks: its id, the grant to fs-manager and its
     * size. */
    wasmos_sys_wasm_fs_request_t list;
    int32_t list_buf;
    int32_t list_grant;
    int32_t list_cap;
    wasmos_future_t idle;
    wasmos_promise_t idle_promise;
    /* The TLS CA roots (KEYRING_IPC_CA_ROOTS_REQ): the store in the keyring's
     * heap (wasmos_keyring_ca_store_t), NULL when no root was loaded, and its
     * size in bytes. ca_bundle is the buffer the bundle is read into, held
     * only while it is read and decoded. ca_tries counts the reads made;
     * ca_pause and ca_wake are the pause before the next one, which the
     * event loop's timeout ends. */
    uint8_t* ca_store;
    uint32_t ca_size;
    int32_t ca_bundle;
    uint32_t ca_tries;
    wasmos_sys_wasm_fs_request_t ca_read;
    wasmos_future_t ca_pause;
    wasmos_promise_t ca_wake;
} keyring_t;

static keyring_t g_keyring = {.ca_bundle = -1};

/* The keyring cannot offer its service: logged, and `rc` (a packed code) ends the
 * task. Only registering the name and reporting ready end it; the keys are
 * optional. */
static int32_t keyring_fail(const char* what, int32_t rc) {
    printf("[keyring] %s: %s\n", what, wasmos_error_code_name((wasmos_error_code_t)rc));
    return rc;
}

/* The keys cannot be read: logged, and the keyring goes on to load the TLS CA
 * roots and offer its service with what it has registered, so nothing waiting
 * for it waits in vain. */
static void keyring_no_keys(keyring_t* kr, const char* what, int32_t rc) {
    printf("[keyring] %s (%s, %d); no further key is read\n",
           what,
           rc < 0 ? wasmos_error_code_name((wasmos_error_code_t)rc) : "no status",
           (int)rc);
    kr->pending = 0;
    kr->state = KEYRING_CA_START;
}

/* Ask for the chunk of the listing at `cursor` into kr->list_buf. */
static wasmos_future_t* keyring_list_send(keyring_t* kr, wasmos_sys_event_loop_t* loop,
                                          int32_t reply_ep, int32_t cursor) {
    wasmos_sys_wasm_fs_request_init(&kr->list);
    return wasmos_sys_wasm_fs_request_send(loop,
                                           &kr->list,
                                           kr->fs_endpoint,
                                           reply_ep,
                                           FS_IPC_READDIR_REQ,
                                           cursor,
                                           kr->list_cap,
                                           kr->list_buf,
                                           kr->list_grant,
                                           0);
}

/* Release the listing buffer, which revokes fs-manager's grant on it. */
static void keyring_list_release(keyring_t* kr) {
    if (kr->list_buf >= 0) {
        (void)wasmos_xfer_buffer_release(kr->list_buf);
    }
    kr->list_buf = -1;
}

static void keyring_hex(const uint8_t* bytes, uint32_t len, char* out) {
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0; i < len; ++i) {
        out[2u * i] = digits[bytes[i] >> 4];
        out[2u * i + 1u] = digits[bytes[i] & 15u];
    }
    out[2u * len] = '\0';
}

/* The table entry of key `id`, or -1. */
static int32_t keyring_key_index(const keyring_t* kr, const uint8_t id[KEYRING_KEY_ID_LEN]) {
    for (uint32_t i = 0; i < kr->key_count; ++i) {
        if (memcmp(kr->keys[i].id, id, KEYRING_KEY_ID_LEN) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* The table entry of digest `digest`, or -1. */
static int32_t keyring_allowed_index(const keyring_t* kr,
                                     const uint8_t digest[KEYRING_DIGEST_LEN]) {
    for (uint32_t i = 0; i < kr->allowed_count; ++i) {
        if (memcmp(kr->allowed[i].digest, digest, KEYRING_DIGEST_LEN) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* Record a key the kernel accepted: 1, or 0 when the table is full. */
static int keyring_remember_key(keyring_t* kr, const uint8_t id[KEYRING_KEY_ID_LEN], int rsa,
                                const char* file) {
    if (keyring_key_index(kr, id) >= 0) {
        return 1;
    }
    if (kr->key_count == KEYRING_MAX_KEYS) {
        return 0;
    }
    keyring_key_t* k = &kr->keys[kr->key_count++];
    memset(k, 0, sizeof(*k));
    memcpy(k->id, id, KEYRING_KEY_ID_LEN);
    k->rsa = rsa ? 1u : 0u;
    snprintf(k->file, sizeof(k->file), "%s", file);
    return 1;
}

static void keyring_forget_key(keyring_t* kr, const uint8_t id[KEYRING_KEY_ID_LEN]) {
    int32_t i = keyring_key_index(kr, id);
    if (i >= 0) {
        kr->keys[i] = kr->keys[--kr->key_count];
    }
}

/* Record a digest the kernel accepted: 1, or 0 when the table is full. */
static int keyring_remember_allowed(keyring_t* kr, const uint8_t digest[KEYRING_DIGEST_LEN],
                                    const char* path) {
    if (keyring_allowed_index(kr, digest) >= 0) {
        return 1;
    }
    if (kr->allowed_count == KEYRING_MAX_ALLOWED) {
        return 0;
    }
    keyring_allowed_t* a = &kr->allowed[kr->allowed_count++];
    memset(a, 0, sizeof(*a));
    memcpy(a->digest, digest, KEYRING_DIGEST_LEN);
    snprintf(a->path, sizeof(a->path), "%s", path);
    return 1;
}

static void keyring_forget_allowed(keyring_t* kr, const uint8_t digest[KEYRING_DIGEST_LEN]) {
    int32_t i = keyring_allowed_index(kr, digest);
    if (i >= 0) {
        kr->allowed[i] = kr->allowed[--kr->allowed_count];
    }
}

/* Keep one more line of allow.lst beside the table's. */
static void keyring_keep_line(keyring_t* kr, const uint8_t digest[KEYRING_DIGEST_LEN],
                              const char* path) {
    int32_t n = keyring_allow_line(digest,
                                   path,
                                   (uint32_t)strlen(path),
                                   kr->kept + kr->kept_len,
                                   KEYRING_KEPT_MAX - kr->kept_len);
    if (n > 0) {
        kr->kept_len += (uint32_t)n;
    }
}

/* Register the key just read, or say why not. The file's name ends each line:
 * console output is test input, and a utility's own errors start with
 * "<name>:". */
static void keyring_take_key(keyring_t* kr) {
    int32_t der_len = keyring_pem_to_der(kr->pem, (uint32_t)kr->pem_len, kr->der, KEYRING_DER_MAX);
    if (der_len < 0) {
        printf("[keyring] skipped, not a PEM public key: %s\n", kr->name);
        return;
    }
    int kind = keyring_der_kind(kr->der, (uint32_t)der_len);
    if (kind == KEYRING_KEY_UNKNOWN) {
        printf("[keyring] skipped, neither an Ed25519 nor an RSA key: %s\n", kr->name);
        return;
    }
    const char* alg = kind == KEYRING_KEY_RSA ? "RSA" : "Ed25519";
    uint8_t id[KEYRING_KEY_ID_LEN];
    char hex[2u * KEYRING_KEY_ID_LEN + 1u];
    keyring_key_id(kr->der, (uint32_t)der_len, id);
    keyring_hex(id, KEYRING_KEY_ID_LEN, hex);
    int32_t rc = wasmos_keyring_register_key((int32_t)(uintptr_t)kr->der, der_len);
    if (rc == WASMOS_ERR_KERNEL_SYSTEM_KEY) {
        kr->have_system = 1;
        memcpy(kr->system_id, id, KEYRING_KEY_ID_LEN);
        snprintf(kr->system_file, sizeof(kr->system_file), "%s", kr->name);
        printf("[keyring] the system key, compiled into the kernel: %s\n", kr->name);
        return;
    }
    if (rc != 0) {
        printf("[keyring] the kernel refused %s key %s (%d): %s\n", alg, hex, (int)rc, kr->name);
        return;
    }
    if (!keyring_remember_key(kr, id, kind == KEYRING_KEY_RSA, kr->name)) {
        /* The tables are the kernel's size, so this cannot fill first; if it
         * did, a key nothing could list or withdraw would stay trusted. */
        (void)wasmos_keyring_unregister_key((int32_t)(uintptr_t)id, KEYRING_KEY_ID_LEN);
        printf("[keyring] skipped, no room to track the key: %s\n", kr->name);
        return;
    }
    kr->trusted++;
    printf("[keyring] trusted %s key %s: %s\n", alg, hex, kr->name);
}

/* Register every digest in the allowlist read at boot. */
static void keyring_take_allowlist(keyring_t* kr) {
    uint8_t digest[KEYRING_DIGEST_LEN];
    char path[KEYRING_ALLOW_PATH_MAX + 1u];
    uint32_t pos = 0;
    uint32_t allowed = 0;
    int rc;
    kr->kept_len = keyring_allow_kept(kr->allow, kr->allow_len, kr->kept, KEYRING_KEPT_MAX);
    while ((rc = keyring_allow_next(
                kr->allow, kr->allow_len, &pos, digest, path, (uint32_t)sizeof(path))) != 0) {
        if (rc < 0) {
            printf("[keyring] skipped a line that holds no digest: allow.lst\n");
            continue;
        }
        int32_t status =
            wasmos_keyring_allow_package((int32_t)(uintptr_t)digest, (int32_t)KEYRING_DIGEST_LEN);
        if (status == 0 && !keyring_remember_allowed(kr, digest, path)) {
            (void)wasmos_keyring_disallow_package((int32_t)(uintptr_t)digest,
                                                  (int32_t)KEYRING_DIGEST_LEN);
            status = WASMOS_ERR_KEYRING_FULL;
        }
        if (status != 0) {
            /* Kept in the file, so it is not lost to the next rewrite. */
            keyring_keep_line(kr, digest, path);
            printf("[keyring] a digest is not in force (%s): allow.lst\n",
                   wasmos_error_code_name((wasmos_error_code_t)status));
            continue;
        }
        allowed++;
    }
    if (allowed > 0u) {
        printf("[keyring] %u package(s) allowed to start anyway: allow.lst\n", (unsigned)allowed);
    }
}

static void keyring_reply_args(int32_t destination, int32_t request_id, int32_t status,
                               int32_t arg1, int32_t arg2) {
    (void)wasmos_ipc_send(destination,
                          wasmos_sys_wasm_async_reply_endpoint(),
                          status == 0 ? KEYRING_IPC_RESP : KEYRING_IPC_ERROR,
                          request_id,
                          status,
                          status == 0 ? arg1 : 0,
                          status == 0 ? arg2 : 0,
                          0);
}

static void keyring_reply(int32_t destination, int32_t request_id, int32_t status) {
    keyring_reply_args(destination, request_id, status, 0, 0);
}

/* allow.lst as it follows from the table, in kr->allow: the kept lines, then a
 * line per allowed digest not being withdrawn. Its length. */
static int32_t keyring_allowlist_text(keyring_t* kr) {
    uint32_t len = kr->kept_len;
    memcpy(kr->allow, kr->kept, kr->kept_len);
    for (uint32_t i = 0; i < kr->allowed_count; ++i) {
        const keyring_allowed_t* a = &kr->allowed[i];
        if (a->withdrawing) {
            continue;
        }
        int32_t n = keyring_allow_line(a->digest,
                                       a->path,
                                       (uint32_t)strlen(a->path),
                                       kr->allow + len,
                                       KEYRING_ALLOW_MAX - len);
        if (n > 0) {
            len += (uint32_t)n;
        }
    }
    kr->allow_len = len;
    return (int32_t)len;
}

/* KEYRING_IPC_LIST_REQ: the listing, line by line into the caller's buffer,
 * as much as fits; answered at once with what was written and how long the
 * whole listing is. The system key comes first, marked as such. */
static void keyring_on_list(keyring_t* kr, const wasmos_ipc_message_t* msg) {
    char line[24u + 2u * KEYRING_KEY_ID_LEN + KEYRING_ALLOW_PATH_MAX + KEYRING_NAME_MAX];
    char hex[2u * KEYRING_KEY_ID_LEN + 1u];
    int32_t written = 0;
    int32_t total = 0;
    if (msg->arg1 < 0 || msg->arg2 < 0) {
        keyring_reply(msg->source, msg->request_id, WASMOS_ERR_KEYRING_BAD_REQUEST);
        return;
    }
    uint32_t first = kr->have_system ? 0u : 1u;
    for (uint32_t i = first; i < 1u + kr->key_count + kr->allowed_count; ++i) {
        int n;
        if (i == 0u) {
            keyring_hex(kr->system_id, KEYRING_KEY_ID_LEN, hex);
            n = snprintf(line, sizeof(line), "key Ed25519 %s %s system\n", hex, kr->system_file);
        } else if (i <= kr->key_count) {
            const keyring_key_t* k = &kr->keys[i - 1u];
            keyring_hex(k->id, KEYRING_KEY_ID_LEN, hex);
            n = snprintf(
                line, sizeof(line), "key %s %s %s\n", k->rsa ? "RSA" : "Ed25519", hex, k->file);
        } else {
            const keyring_allowed_t* a = &kr->allowed[i - 1u - kr->key_count];
            keyring_hex(a->digest, KEYRING_KEY_ID_LEN, hex);
            n = snprintf(line, sizeof(line), "allow %s %s\n", hex, a->path[0] ? a->path : "?");
        }
        if (n <= 0 || n >= (int)sizeof(line)) {
            continue;
        }
        if (written == total && written + n <= msg->arg2 &&
            wasmos_xfer_buffer_write(msg->arg0, line, n, msg->arg1 + written) == 0) {
            written += n;
        }
        total += n;
    }
    keyring_reply_args(msg->source, msg->request_id, 0, written, total);
}

/* KEYRING_IPC_CA_ROOTS_REQ: the store, written whole at offset arg1 of the
 * transfer buffer arg0 the caller lends WRITE, when it fits the arg2 bytes
 * there; answered at once with the bytes written and the store's size.
 * A store that does not fit is not written: written is 0, and the caller asks
 * again with a buffer of the size answered. Any process may ask: the roots
 * are public. The keyring keeps nothing of the request. */
static void keyring_on_ca_roots(const keyring_t* kr, const wasmos_ipc_message_t* msg) {
    if (!kr->ca_store) {
        keyring_reply(msg->source, msg->request_id, WASMOS_ERR_KEYRING_NO_CA_ROOTS);
        return;
    }
    int32_t written = 0;
    if ((uint32_t)msg->arg2 >= kr->ca_size) {
        const int32_t rc =
            wasmos_xfer_buffer_write(msg->arg0, kr->ca_store, (int32_t)kr->ca_size, msg->arg1);
        if (rc != 0) {
            keyring_reply(msg->source, msg->request_id, rc < 0 ? rc : WASMOS_ERR_KEYRING_STAGE);
            return;
        }
        written = (int32_t)kr->ca_size;
    }
    keyring_reply_args(msg->source, msg->request_id, 0, written, (int32_t)kr->ca_size);
}

/* No TLS CA root is held: logged; KEYRING_IPC_CA_ROOTS_REQ answers
 * WASMOS_ERR_KEYRING_NO_CA_ROOTS. */
static void keyring_no_ca(const char* what, int32_t rc) {
    printf("[keyring] no TLS CA roots, %s (%s): " KEYRING_CA_BUNDLE "\n",
           what,
           rc < 0 ? wasmos_error_code_name((wasmos_error_code_t)rc) : "no status");
}

/* Build the CA store from the `len` bytes of the bundle in kr->ca_bundle: each
 * CERTIFICATE block decoded to DER, in bundle order, behind a header and an
 * offset/length table (wasmos_keyring_ca_store_t), in the keyring's heap. The
 * heap is sized before the bundle is mapped, since a store is never larger
 * than its bundle and 16 bytes: a block's BEGIN and END lines alone outweigh
 * its table entry, and base64 is longer than what it decodes to. Blocks of
 * other labels are passed over; a malformed CERTIFICATE block is skipped. 0
 * with kr->ca_store set, or the packed code of the step that failed. */
static int32_t keyring_ca_build(keyring_t* kr, uint32_t len) {
    const uint32_t table = (uint32_t)sizeof(wasmos_keyring_ca_store_t);
    const uint32_t entry = (uint32_t)sizeof(wasmos_keyring_ca_root_t);
    uint8_t* out = (uint8_t*)malloc(len + table);
    if (!out) {
        return WASMOS_ERR_KEYRING_NO_MEMORY;
    }
    int32_t at = wasmos_xfer_buffer_map(kr->ca_bundle);
    if (at < 0) {
        free(out);
        return at;
    }
    const char* pem = (const char*)(uintptr_t)at;
    uint32_t pos = 0;
    uint32_t count = 0;
    uint32_t skipped = 0;
    int32_t n;
    while ((n = keyring_pem_next_cert(pem, len, &pos, NULL, 0)) != 0) {
        if (n < 0) {
            ++skipped;
        } else {
            ++count;
        }
    }
    if (skipped > 0u) {
        printf("[keyring] skipped %u malformed CERTIFICATE block(s): " KEYRING_CA_BUNDLE "\n",
               (unsigned)skipped);
    }
    if (count == 0u) {
        (void)wasmos_xfer_buffer_unmap(kr->ca_bundle);
        free(out);
        return WASMOS_ERR_KEYRING_NO_CA_ROOTS;
    }
    const uint32_t size = len + table;
    uint32_t used = table + count * entry;
    uint32_t i = 0;
    pos = 0;
    while (i < count && used <= size &&
           (n = keyring_pem_next_cert(pem, len, &pos, out + used, size - used)) != 0) {
        if (n < 0) {
            continue;
        }
        wasmos_keyring_ca_root_t root = {.offset = used, .length = (uint32_t)n};
        memcpy(out + table + i * entry, &root, sizeof(root));
        used += (uint32_t)n;
        ++i;
    }
    (void)wasmos_xfer_buffer_unmap(kr->ca_bundle);
    if (i < count) {
        /* The table was sized for `count`: the store holds `i` entries, so
         * the DER that follows the table moves down over the unused ones. */
        const uint32_t from = table + count * entry;
        const uint32_t to = table + i * entry;
        memmove(out + to, out + from, used - from);
        for (uint32_t k = 0; k < i; ++k) {
            wasmos_keyring_ca_root_t root;
            memcpy(&root, out + table + k * entry, sizeof(root));
            root.offset -= from - to;
            memcpy(out + table + k * entry, &root, sizeof(root));
        }
        used -= from - to;
    }
    if (i == 0u) {
        free(out);
        return WASMOS_ERR_KEYRING_NO_CA_ROOTS;
    }
    wasmos_keyring_ca_store_t header = {
        .version = WASMOS_KEYRING_CA_STORE_VERSION,
        .generation = 1u,
        .count = i,
        .size = used,
    };
    memcpy(out, &header, sizeof(header));
    uint8_t* fit = (uint8_t*)realloc(out, used);
    kr->ca_store = fit ? fit : out;
    kr->ca_size = used;
    printf("[keyring] published %u TLS CA root(s), generation %u, %u bytes: " KEYRING_CA_BUNDLE
           "\n",
           (unsigned)i,
           (unsigned)header.generation,
           (unsigned)used);
    return 0;
}

/* Whether a failure to read the bundle is for want of a resource -- a full
 * queue, fs-manager's cap on this process's plain-IPC requests in flight
 * (WASMOS_ERR_FS_CLIENT_INFLIGHT, the one retryable fs code,
 * docs/architecture/33-completion-ports.md, "Plain IPC"), a not yet ready
 * backend, a lost delivery -- that a later read may have; any other is the
 * bundle's own answer, WASMOS_ERR_FS_BUSY included. fs-manager's end is not one:
 * it is a critical unit of the supervisor's boot chain, whose end halts the
 * system (src/services/supervisor/supervisor.c), so it is never restarted
 * under a running keyring. */
static int keyring_ca_transient(int32_t rc) {
    return rc == WASMOS_FULL || rc == WASMOS_AGAIN || rc == WASMOS_TIMEOUT ||
           rc == WASMOS_ERR_FS_CLIENT_INFLIGHT || rc == WASMOS_ERR_FS_NOT_READY ||
           rc == WASMOS_ERR_FS_NO_CLIENT_SLOT || rc == WASMOS_ERR_FS_BACKEND_IPC ||
           rc == WASMOS_ERR_FS_REPLY_SEND || rc == WASMOS_ERR_KEYRING_STAGE;
}

/* The event loop's timeout during a pause between reads of the bundle: it
 * ends the pause (keyring_t.ca_wake). */
static void keyring_ca_wake(void* user) {
    keyring_t* kr = (keyring_t*)user;
    (void)wasmos_promise_resolve(&kr->ca_wake, 0);
}

/* A read of the bundle failed with `rc`: logged as the reason there are no
 * roots, unless it is transient and a try is left, when the next read waits
 * out a pause on the event loop. The next state. */
static keyring_state_t keyring_ca_failed(keyring_t* kr, wasmos_sys_event_loop_t* loop,
                                         const char* what, int32_t rc) {
    if (!keyring_ca_transient(rc) || kr->ca_tries >= KEYRING_CA_TRIES) {
        keyring_no_ca(what, rc);
        return KEYRING_REGISTERING;
    }
    printf("[keyring] %s (%s), read again: " KEYRING_CA_BUNDLE "\n",
           what,
           wasmos_error_code_name((wasmos_error_code_t)rc));
    wasmos_future_init(&kr->ca_pause, &kr->ca_wake);
    loop->poll_timeout_ms = KEYRING_CA_RETRY_MS << (kr->ca_tries - 1u);
    loop->on_timeout = keyring_ca_wake;
    loop->timeout_user = kr;
    return KEYRING_CA_WAITING;
}

/* The hex digits a withdrawal names, read from the caller's buffer into `hex`
 * (at most 2 * id_len): their count, or WASMOS_ERR_KEYRING_BAD_REQUEST. */
static int32_t keyring_read_prefix(const wasmos_ipc_message_t* msg, char* hex, uint32_t id_len) {
    if (msg->arg2 <= 0 || msg->arg2 > (int32_t)(2u * id_len) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, hex, msg->arg2, msg->arg1) != 0) {
        return WASMOS_ERR_KEYRING_BAD_REQUEST;
    }
    return msg->arg2;
}

/* The one table entry whose leading hex digits are `hex`: its index, or a
 * WASMOS_ERR_KEYRING_* code. `ids` are `count` entries of `stride` bytes, each
 * starting with an id of `id_len` bytes; an entry being withdrawn is not one. */
static int32_t keyring_find(const char* hex, uint32_t hex_len, const uint8_t* ids, uint32_t count,
                            uint32_t stride, uint32_t id_len, uint32_t withdrawing_at) {
    int32_t found = WASMOS_ERR_KEYRING_NO_MATCH;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = ids + i * stride;
        int m = keyring_hex_prefix_match(hex, hex_len, entry, id_len);
        if (m < 0) {
            return WASMOS_ERR_KEYRING_BAD_REQUEST;
        }
        if (m == 1 && entry[withdrawing_at] == 0u) {
            if (found >= 0) {
                return WASMOS_ERR_KEYRING_AMBIGUOUS;
            }
            found = (int32_t)i;
        }
    }
    return found;
}

/* KEYRING_IPC_REMOVE_KEY_REQ: the key is marked; `job` deletes its file and then
 * withdraws it from the kernel. The system key is refused. */
static int32_t keyring_take_remove_key(keyring_t* kr, const wasmos_ipc_message_t* msg,
                                       keyring_job_t* job) {
    char hex[2u * KEYRING_KEY_ID_LEN];
    int32_t n = keyring_read_prefix(msg, hex, KEYRING_KEY_ID_LEN);
    if (n < 0) {
        return n;
    }
    if (kr->have_system &&
        keyring_hex_prefix_match(hex, (uint32_t)n, kr->system_id, KEYRING_KEY_ID_LEN) == 1) {
        return WASMOS_ERR_KERNEL_SYSTEM_KEY;
    }
    int32_t i = keyring_find(hex,
                             (uint32_t)n,
                             kr->keys[0].id,
                             kr->key_count,
                             (uint32_t)sizeof(keyring_key_t),
                             KEYRING_KEY_ID_LEN,
                             (uint32_t)offsetof(keyring_key_t, withdrawing));
    if (i < 0) {
        return i;
    }
    keyring_key_t* k = &kr->keys[i];
    k->withdrawing = 1u;
    job->kind = KEYRING_JOB_REMOVE_KEY;
    memcpy(job->what, k->id, KEYRING_KEY_ID_LEN);
    snprintf(job->path, sizeof(job->path), "%s/%s", KEYRING_DIR, k->file);
    return 0;
}

/* KEYRING_IPC_DISALLOW_REQ: the digest is marked; `job` rewrites allow.lst without
 * it and then withdraws it from the kernel. */
static int32_t keyring_take_disallow(keyring_t* kr, const wasmos_ipc_message_t* msg,
                                     keyring_job_t* job) {
    char hex[2u * KEYRING_DIGEST_LEN];
    int32_t n = keyring_read_prefix(msg, hex, KEYRING_DIGEST_LEN);
    if (n < 0) {
        return n;
    }
    int32_t i = keyring_find(hex,
                             (uint32_t)n,
                             kr->allowed[0].digest,
                             kr->allowed_count,
                             (uint32_t)sizeof(keyring_allowed_t),
                             KEYRING_DIGEST_LEN,
                             (uint32_t)offsetof(keyring_allowed_t, withdrawing));
    if (i < 0) {
        return i;
    }
    kr->allowed[i].withdrawing = 1u;
    job->kind = KEYRING_JOB_DISALLOW;
    memcpy(job->what, kr->allowed[i].digest, KEYRING_DIGEST_LEN);
    return 0;
}

/* A request already satisfied: answered at once, nothing to write. */
#define KEYRING_ALREADY 1

/* KEYRING_IPC_ALLOW_REQ: the digest is allowed in the kernel and recorded; `job`
 * rewrites allow.lst, or withdraws it again when that fails. */
static int32_t keyring_take_allow(keyring_t* kr, const wasmos_ipc_message_t* msg,
                                  keyring_job_t* job) {
    char payload[KEYRING_DIGEST_LEN + KEYRING_ALLOW_PATH_MAX];
    if (msg->arg2 < (int32_t)KEYRING_DIGEST_LEN || msg->arg2 > (int32_t)sizeof(payload) ||
        msg->arg1 < 0 || wasmos_xfer_buffer_read(msg->arg0, payload, msg->arg2, msg->arg1) != 0) {
        return WASMOS_ERR_KEYRING_BAD_REQUEST;
    }
    const uint8_t* digest = (const uint8_t*)payload;
    int32_t at = keyring_allowed_index(kr, digest);
    if (at >= 0) {
        return kr->allowed[at].withdrawing ? WASMOS_ERR_KEYRING_BUSY : KEYRING_ALREADY;
    }
    if (kr->allowed_count == KEYRING_MAX_ALLOWED) {
        return WASMOS_ERR_KEYRING_FULL;
    }
    /* The path as recorded: control characters become '?', so a line of
     * allow.lst stays one line (keyring_allow_line writes it the same way). */
    char shown[KEYRING_ALLOW_PATH_MAX + 1u];
    uint32_t n = (uint32_t)msg->arg2 - KEYRING_DIGEST_LEN;
    for (uint32_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)payload[KEYRING_DIGEST_LEN + i];
        shown[i] = (c < 0x20u || c == 0x7fu) ? '?' : (char)c;
    }
    shown[n] = '\0';
    int32_t rc =
        wasmos_keyring_allow_package((int32_t)(uintptr_t)digest, (int32_t)KEYRING_DIGEST_LEN);
    if (rc != 0) {
        return rc;
    }
    (void)keyring_remember_allowed(kr, digest, shown);
    job->kind = KEYRING_JOB_ALLOW;
    memcpy(job->what, digest, KEYRING_DIGEST_LEN);
    char hex[2u * KEYRING_KEY_ID_LEN + 1u];
    keyring_hex(digest, KEYRING_KEY_ID_LEN, hex);
    printf("[keyring] allowed package %s to start anyway: %s\n", hex, n ? shown : "?");
    return 0;
}

/* A file name in KEYRING_DIR for key `id` that no recorded key's file has: the
 * first variant free (keyring_key_file_name); 0 when every variant is taken. */
static int keyring_free_file_name(const keyring_t* kr, const uint8_t id[KEYRING_KEY_ID_LEN],
                                  char name[13]) {
    for (uint32_t v = 0; v < KEYRING_KEY_FILE_VARIANTS; ++v) {
        keyring_key_file_name(id, v, name);
        int taken = kr->have_system && strcmp(kr->system_file, name) == 0;
        for (uint32_t i = 0; i < kr->key_count && !taken; ++i) {
            taken = strcmp(kr->keys[i].file, name) == 0;
        }
        if (!taken) {
            return 1;
        }
    }
    return 0;
}

/* KEYRING_IPC_ADD_KEY_REQ: the key is registered in the kernel and recorded;
 * `job` writes its PEM file, or withdraws it again when that fails. A key the
 * keyring holds already is answered at once: its file exists. */
static int32_t keyring_take_add_key(keyring_t* kr, const wasmos_ipc_message_t* msg,
                                    keyring_job_t* job) {
    if (msg->arg2 <= 0 || msg->arg2 > (int32_t)sizeof(job->data) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, job->data, msg->arg2, msg->arg1) != 0) {
        return WASMOS_ERR_KEYRING_BAD_REQUEST;
    }
    job->len = msg->arg2;
    int32_t der_len =
        keyring_pem_to_der(job->data, (uint32_t)job->len, kr->der, (uint32_t)sizeof(kr->der));
    int kind = der_len > 0 ? keyring_der_kind(kr->der, (uint32_t)der_len) : KEYRING_KEY_UNKNOWN;
    if (kind == KEYRING_KEY_UNKNOWN) {
        return WASMOS_ERR_KEYRING_NOT_A_KEY;
    }
    uint8_t id[KEYRING_KEY_ID_LEN];
    keyring_key_id(kr->der, (uint32_t)der_len, id);
    int32_t at = keyring_key_index(kr, id);
    if (at >= 0) {
        return kr->keys[at].withdrawing ? WASMOS_ERR_KEYRING_BUSY : KEYRING_ALREADY;
    }
    if (kr->have_system && memcmp(id, kr->system_id, KEYRING_KEY_ID_LEN) == 0) {
        return KEYRING_ALREADY;
    }
    char name[13];
    if (kr->key_count == KEYRING_MAX_KEYS || !keyring_free_file_name(kr, id, name)) {
        return WASMOS_ERR_KEYRING_FULL;
    }
    int32_t rc = wasmos_keyring_register_key((int32_t)(uintptr_t)kr->der, der_len);
    if (rc != 0) {
        return rc;
    }
    (void)keyring_remember_key(kr, id, kind == KEYRING_KEY_RSA, name);
    kr->trusted++;
    job->kind = KEYRING_JOB_ADD_KEY;
    memcpy(job->what, id, KEYRING_KEY_ID_LEN);
    snprintf(job->path, sizeof(job->path), "%s/%s", KEYRING_DIR, name);
    char hex[2u * KEYRING_KEY_ID_LEN + 1u];
    keyring_hex(id, KEYRING_KEY_ID_LEN, hex);
    printf("[keyring] trusted %s key %s: %s\n",
           kind == KEYRING_KEY_RSA ? "RSA" : "Ed25519",
           hex,
           name);
    return 0;
}

/* Whether the buffer a request names (arg0, arg1 offset, arg2 size) is one
 * its sender lent the keyring with `rights`. The keyring holds borrows of many
 * processes at once -- every TLS client lends it WRITE until its roots are
 * written -- and buffer ids are not secret, so a request may reach only a
 * buffer of its own sender (docs/architecture/12-dma-transfers.md,
 * xfer_buffer_lent_by). */
static int keyring_sender_lent(const wasmos_ipc_message_t* msg, int32_t rights) {
    const int32_t owner = wasmos_ipc_endpoint_owner(msg->source);
    return msg->arg1 >= 0 && msg->arg2 >= 0 && (int64_t)msg->arg1 + msg->arg2 <= INT32_MAX &&
           owner > 0 && wasmos_xfer_buffer_lent_by(msg->arg0, owner, rights) == 0;
}

/* A change request: answered at once when it is refused or already satisfied;
 * otherwise queued to be written down and answered by the task, which is woken.
 * LIST and CA_ROOTS write into the sender's buffer and need it lent WRITE; a
 * change reads its payload from it and needs it lent READ. */
static void keyring_on_request(void* user, const wasmos_ipc_message_t* msg) {
    keyring_t* kr = (keyring_t*)user;
    int32_t rc;
    const int writes = msg->type == KEYRING_IPC_LIST_REQ || msg->type == KEYRING_IPC_CA_ROOTS_REQ;
    if (!keyring_sender_lent(msg, writes ? WASMOS_BUFFER_GRANT_WRITE : WASMOS_BUFFER_GRANT_READ)) {
        keyring_reply(msg->source, msg->request_id, WASMOS_ERR_KEYRING_BAD_REQUEST);
        return;
    }
    if (msg->type == KEYRING_IPC_LIST_REQ) {
        keyring_on_list(kr, msg);
        return;
    }
    if (msg->type == KEYRING_IPC_CA_ROOTS_REQ) {
        keyring_on_ca_roots(kr, msg);
        return;
    }
    if (kr->job_count == KEYRING_QUEUE) {
        rc = WASMOS_ERR_KEYRING_BUSY;
    } else if (wasmos_ipc_endpoint_has_cap(msg->source, WASMOS_CAP_KEYRING_ADMIN) != 1) {
        rc = WASMOS_ERR_KEYRING_NOT_AUTHORIZED;
    } else {
        keyring_job_t* job = &kr->jobs[(kr->job_head + kr->job_count) % KEYRING_QUEUE];
        switch (msg->type) {
        case KEYRING_IPC_ALLOW_REQ:
            rc = keyring_take_allow(kr, msg, job);
            break;
        case KEYRING_IPC_ADD_KEY_REQ:
            rc = keyring_take_add_key(kr, msg, job);
            break;
        case KEYRING_IPC_REMOVE_KEY_REQ:
            rc = keyring_take_remove_key(kr, msg, job);
            break;
        default:
            rc = keyring_take_disallow(kr, msg, job);
            break;
        }
        if (rc == KEYRING_ALREADY) {
            rc = 0;
        } else if (rc == 0) {
            job->source = msg->source;
            job->request_id = msg->request_id;
            kr->job_count++;
            if (kr->idle_armed) {
                (void)wasmos_promise_resolve(&kr->idle_promise, 0);
            }
            return;
        }
    }
    keyring_reply(msg->source, msg->request_id, rc);
}

/* The head job has been written down (`status` 0) or could not be: complete its
 * change or undo it, so it is either in force and recorded or neither, and
 * answer. */
static void keyring_finish_job(keyring_t* kr, keyring_job_t* job, int32_t status) {
    char hex[2u * KEYRING_KEY_ID_LEN + 1u];
    keyring_hex(job->what, KEYRING_KEY_ID_LEN, hex);
    switch (job->kind) {
    case KEYRING_JOB_ADD_KEY:
        if (status != 0) {
            (void)wasmos_keyring_unregister_key((int32_t)(uintptr_t)job->what, KEYRING_KEY_ID_LEN);
            keyring_forget_key(kr, job->what);
            kr->trusted--;
            printf("[keyring] key %s not trusted after all, cannot write: %s\n", hex, job->path);
        }
        break;
    case KEYRING_JOB_ALLOW:
        if (status != 0) {
            (void)wasmos_keyring_disallow_package((int32_t)(uintptr_t)job->what,
                                                  (int32_t)KEYRING_DIGEST_LEN);
            keyring_forget_allowed(kr, job->what);
            printf("[keyring] package %s not allowed after all, cannot write: allow.lst\n", hex);
        }
        break;
    case KEYRING_JOB_REMOVE_KEY: {
        int32_t at = keyring_key_index(kr, job->what);
        if (status == 0) {
            status =
                wasmos_keyring_unregister_key((int32_t)(uintptr_t)job->what, KEYRING_KEY_ID_LEN);
        }
        if (status == 0) {
            printf("[keyring] withdrew %s key %s: %s\n",
                   at >= 0 && kr->keys[at].rsa ? "RSA" : "Ed25519",
                   hex,
                   job->path);
            keyring_forget_key(kr, job->what);
            kr->trusted--;
        } else if (at >= 0) {
            kr->keys[at].withdrawing = 0u;
        }
        break;
    }
    case KEYRING_JOB_DISALLOW: {
        int32_t at = keyring_allowed_index(kr, job->what);
        if (status == 0) {
            status = wasmos_keyring_disallow_package((int32_t)(uintptr_t)job->what,
                                                     (int32_t)KEYRING_DIGEST_LEN);
        }
        if (status == 0) {
            printf("[keyring] withdrew allowed package %s: %s\n",
                   hex,
                   at >= 0 && kr->allowed[at].path[0] ? kr->allowed[at].path : "?");
            keyring_forget_allowed(kr, job->what);
        } else if (at >= 0) {
            kr->allowed[at].withdrawing = 0u;
        }
        break;
    }
    }
    keyring_reply(job->source, job->request_id, status);
}

/* Stage `len` bytes at the start of a buffer of `size` bytes for `endpoint` to
 * read and write: the buffer id, or the packed code of the step that failed. */
static int32_t keyring_stage(const void* data, int32_t len, int32_t size, int32_t endpoint,
                             int32_t* borrow) {
    int32_t bid = wasmos_xfer_buffer_acquire(size);
    if (bid < 0) {
        return bid;
    }
    if (wasmos_xfer_buffer_write(bid, data, len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return WASMOS_ERR_KEYRING_STAGE;
    }
    *borrow = wasmos_xfer_buffer_borrow(endpoint, bid, 3 /* READ|WRITE */);
    if (*borrow < 0) {
        int32_t rc = *borrow;
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    return bid;
}

static int32_t keyring_resume(void* user, uintptr_t* out_value) {
    keyring_t* kr = (keyring_t*)user;
    wasmos_sys_event_loop_t* loop = wasmos_sys_wasm_async_event_loop();
    int32_t reply_ep = wasmos_sys_wasm_async_reply_endpoint();
    uintptr_t value = 0;
    int32_t rc = 0;
    int32_t got = 0; /* bytes an FS read or write reported */
    (void)out_value;

    for (;;) {
        switch (kr->state) {
        case KEYRING_START: {
            /* Without its request handlers the keyring could announce itself and
             * never answer a change, leaving every client waiting: that ends it. */
            if (wasmos_sys_event_register(loop, KEYRING_IPC_ALLOW_REQ, keyring_on_request, kr) !=
                    0 ||
                wasmos_sys_event_register(loop, KEYRING_IPC_ADD_KEY_REQ, keyring_on_request, kr) !=
                    0 ||
                wasmos_sys_event_register(loop, KEYRING_IPC_LIST_REQ, keyring_on_request, kr) !=
                    0 ||
                wasmos_sys_event_register(
                    loop, KEYRING_IPC_REMOVE_KEY_REQ, keyring_on_request, kr) != 0 ||
                wasmos_sys_event_register(loop, KEYRING_IPC_DISALLOW_REQ, keyring_on_request, kr) !=
                    0 ||
                wasmos_sys_event_register(loop, KEYRING_IPC_CA_ROOTS_REQ, keyring_on_request, kr) !=
                    0) {
                return keyring_fail("cannot receive change requests", WASMOS_ERR_KEYRING_HANDLER);
            }
            kr->fs_endpoint = wasmos_fs_endpoint();
            if (kr->fs_endpoint < 0) {
                keyring_no_keys(kr, "no filesystem service", kr->fs_endpoint);
                break;
            }
            /* fs-manager lists the client's working directory. */
            static const char dir[] = KEYRING_DIR;
            int32_t borrow = 0;
            kr->staged = keyring_stage(
                dir, (int32_t)sizeof(dir), (int32_t)sizeof(dir), kr->fs_endpoint, &borrow);
            if (kr->staged < 0) {
                keyring_no_keys(kr, "cannot stage the directory path", kr->staged);
                break;
            }
            wasmos_sys_wasm_fs_request_init(&kr->chdir);
            kr->pending = wasmos_sys_wasm_fs_request_send(loop,
                                                          &kr->chdir,
                                                          kr->fs_endpoint,
                                                          reply_ep,
                                                          FS_IPC_CHDIR_REQ,
                                                          (int32_t)(sizeof(dir) - 1u),
                                                          0,
                                                          kr->staged,
                                                          borrow,
                                                          0);
            if (!kr->pending) {
                (void)wasmos_xfer_buffer_release(kr->staged);
                keyring_no_keys(kr, "cannot change to " KEYRING_DIR, WASMOS_ERR_KEYRING_STAGE);
                break;
            }
            kr->state = KEYRING_CHDIRING;
            break;
        }
        case KEYRING_CHDIRING:
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            (void)wasmos_xfer_buffer_release(kr->staged);
            if (rc != 0 || wasmos_sys_wasm_fs_request_reply(&kr->chdir)->arg0 < 0) {
                keyring_no_keys(kr,
                                "no " KEYRING_DIR " directory",
                                rc != 0 ? rc : wasmos_sys_wasm_fs_request_reply(&kr->chdir)->arg0);
                break;
            }
            kr->listing_len = 0;
            kr->listing_cut = 0;
            kr->list_cap = wasmos_xfer_buffer_size();
            kr->list_buf = kr->list_cap > 0 ? wasmos_xfer_buffer_acquire(kr->list_cap) : -1;
            kr->list_grant = kr->list_buf >= 0
                                 ? wasmos_xfer_buffer_borrow(
                                       kr->fs_endpoint, kr->list_buf, WASMOS_BUFFER_GRANT_WRITE)
                                 : -1;
            kr->pending = kr->list_grant >= 0 ? keyring_list_send(kr, loop, reply_ep, 0) : NULL;
            if (!kr->pending) {
                keyring_list_release(kr);
                keyring_no_keys(kr, "cannot list " KEYRING_DIR, WASMOS_ERR_KEYRING_STAGE);
                break;
            }
            kr->state = KEYRING_LISTING;
            break;
        case KEYRING_LISTING: {
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            const wasmos_ipc_message_t* chunk = wasmos_sys_wasm_fs_request_reply(&kr->list);
            if (rc != 0 || chunk->type != FS_IPC_RESP || chunk->arg0 != 0 || chunk->arg1 < 0 ||
                chunk->arg1 > kr->list_cap) {
                keyring_list_release(kr);
                /* An FS_IPC_ERROR rejects the future with a bare failure, so
                 * the reply's packed code is the reason when there is one. */
                keyring_no_keys(kr,
                                "cannot list " KEYRING_DIR,
                                chunk->arg0 < 0 ? chunk->arg0
                                                : (rc != 0 ? rc : WASMOS_ERR_FS_BUFFER));
                break;
            }
            /* As much of the chunk as KEYRING_LISTING_MAX still holds; a
             * listing that runs past it is cut, and the rest not asked for. */
            uint32_t take = (uint32_t)chunk->arg1;
            if (take > KEYRING_LISTING_MAX - kr->listing_len) {
                take = KEYRING_LISTING_MAX - kr->listing_len;
                kr->listing_cut = 1;
            }
            if (take > 0u &&
                wasmos_xfer_buffer_read(
                    kr->list_buf, kr->listing + kr->listing_len, (int32_t)take, 0) != 0) {
                keyring_list_release(kr);
                keyring_no_keys(
                    kr, "cannot read the listing of " KEYRING_DIR, WASMOS_ERR_FS_BUFFER);
                break;
            }
            kr->listing_len += take;
            if (chunk->arg3 > 0 && !kr->listing_cut) {
                kr->pending = keyring_list_send(kr, loop, reply_ep, chunk->arg3);
                if (kr->pending) {
                    break; /* the next chunk */
                }
                kr->listing_cut = 1;
            }
            keyring_list_release(kr);
            if (kr->listing_cut) {
                printf("[keyring] the listing of " KEYRING_DIR
                       " is longer than %u bytes; the keys past it are not read\n",
                       (unsigned)KEYRING_LISTING_MAX);
            }
            kr->listing_len = keyring_listing_usable(kr->listing, kr->listing_len, kr->listing_cut);
            kr->pos = 0;
            kr->state = KEYRING_NEXT;
            break;
        }
        case KEYRING_NEXT:
            if (!keyring_listing_next(
                    kr->listing, kr->listing_len, &kr->pos, kr->name, KEYRING_NAME_MAX)) {
                /* An absent allowlist is the usual case: nothing is allowed. */
                kr->allow_len = 0;
                kr->pending = wasmos_sys_wasm_fs_open_async(
                    loop, &kr->op, kr->fs_endpoint, reply_ep, KEYRING_ALLOW_FILE, O_RDONLY, 0);
                kr->state = kr->pending ? KEYRING_ALLOW_OPENING : KEYRING_CA_START;
                break;
            }
            snprintf(kr->path, sizeof(kr->path), "%s/%s", KEYRING_DIR, kr->name);
            kr->pending = wasmos_sys_wasm_fs_open_async(
                loop, &kr->op, kr->fs_endpoint, reply_ep, kr->path, O_RDONLY, 0);
            if (!kr->pending) {
                printf("[keyring] skipped, cannot open: %s\n", kr->name);
                break;
            }
            kr->state = KEYRING_OPENING;
            break;
        case KEYRING_OPENING:
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->fd = wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            if (rc != 0 || kr->fd < 0) {
                printf("[keyring] skipped, cannot open: %s\n", kr->name);
                kr->state = KEYRING_NEXT;
                break;
            }
            kr->pem_len = 0;
            kr->pending = 0;
            kr->state = KEYRING_READING;
            break;
        case KEYRING_READING:
            /* Read until the end of the file or a full buffer: one read may
             * return less than the file holds. */
            if (!kr->pending) {
                if (kr->pem_len < KEYRING_PEM_MAX) {
                    kr->pending = wasmos_sys_wasm_fs_read_async(loop,
                                                                &kr->op,
                                                                kr->fs_endpoint,
                                                                reply_ep,
                                                                kr->fd,
                                                                0,
                                                                KEYRING_PEM_MAX - kr->pem_len,
                                                                0);
                }
                if (!kr->pending) {
                    if (kr->pem_len < KEYRING_PEM_MAX) {
                        kr->pem_len = -1; /* the read could not be started */
                    }
                    kr->pending = wasmos_sys_wasm_fs_close_async(
                        loop, &kr->op, kr->fs_endpoint, reply_ep, kr->fd, 0);
                    kr->state = KEYRING_CLOSING;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            got = wasmos_sys_wasm_fs_operation_finish(
                &kr->op, kr->pem + kr->pem_len, KEYRING_PEM_MAX - kr->pem_len, 0);
            kr->pending = 0;
            if (rc != 0 || got < 0) {
                kr->pem_len = -1;
            } else if (got > 0) {
                kr->pem_len += got;
                break; /* read on */
            }
            kr->pending =
                wasmos_sys_wasm_fs_close_async(loop, &kr->op, kr->fs_endpoint, reply_ep, kr->fd, 0);
            kr->state = KEYRING_CLOSING;
            break;
        case KEYRING_CLOSING:
            if (kr->pending) {
                rc = wasmos_future_await(kr->pending, &value);
                if (rc == WASMOS_WASM_AWAIT_PENDING) {
                    return WASMOS_WASM_TASK_YIELDED;
                }
                (void)wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            }
            if (kr->pem_len > 0) {
                keyring_take_key(kr);
            } else {
                printf("[keyring] skipped, cannot read: %s\n", kr->name);
            }
            kr->state = KEYRING_NEXT;
            break;
        case KEYRING_ALLOW_OPENING:
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->fd = wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            kr->pending = 0;
            if (rc != 0 || kr->fd < 0) {
                kr->state = KEYRING_CA_START;
                break;
            }
            kr->state = KEYRING_ALLOW_READING;
            break;
        case KEYRING_ALLOW_READING:
            if (!kr->pending) {
                uint32_t room = KEYRING_ALLOW_MAX - kr->allow_len;
                if (room > KEYRING_READ_CHUNK) {
                    room = KEYRING_READ_CHUNK;
                }
                kr->pending = room == 0u ? 0
                                         : wasmos_sys_wasm_fs_read_async(loop,
                                                                         &kr->op,
                                                                         kr->fs_endpoint,
                                                                         reply_ep,
                                                                         kr->fd,
                                                                         0,
                                                                         (int32_t)room,
                                                                         0);
                if (!kr->pending) {
                    kr->state = KEYRING_ALLOW_CLOSING;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            got = wasmos_sys_wasm_fs_operation_finish(&kr->op,
                                                      kr->allow + kr->allow_len,
                                                      (int32_t)(KEYRING_ALLOW_MAX - kr->allow_len),
                                                      0);
            kr->pending = 0;
            if (rc != 0 || got <= 0) {
                kr->state = KEYRING_ALLOW_CLOSING;
            } else {
                kr->allow_len += (uint32_t)got;
            }
            break;
        case KEYRING_ALLOW_CLOSING:
            if (!kr->pending) {
                kr->pending = wasmos_sys_wasm_fs_close_async(
                    loop, &kr->op, kr->fs_endpoint, reply_ep, kr->fd, 0);
                if (!kr->pending) {
                    keyring_take_allowlist(kr);
                    kr->state = KEYRING_CA_START;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            (void)wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            kr->pending = 0;
            keyring_take_allowlist(kr);
            kr->state = KEYRING_CA_START;
            break;
        case KEYRING_CA_START: {
            /* The bundle comes back in the buffer the path goes out in: the
             * keyring owns it and lends fs-manager READ|WRITE for the one
             * FS_IPC_READ_PATH_REQ (docs/architecture/12-dma-transfers.md). */
            static const char bundle[] = KEYRING_CA_BUNDLE;
            int32_t grant = 0;
            kr->pending = 0;
            kr->state = KEYRING_REGISTERING;
            if (kr->fs_endpoint < 0) {
                keyring_no_ca("no filesystem service", kr->fs_endpoint);
                break;
            }
            ++kr->ca_tries;
            kr->ca_bundle = keyring_stage(bundle,
                                          (int32_t)(sizeof(bundle) - 1u),
                                          (int32_t)KEYRING_CA_BUNDLE_MAX,
                                          kr->fs_endpoint,
                                          &grant);
            if (kr->ca_bundle < 0) {
                rc = kr->ca_bundle;
                kr->ca_bundle = -1;
                kr->state = keyring_ca_failed(kr, loop, "cannot stage the bundle's path", rc);
                break;
            }
            wasmos_sys_wasm_fs_request_init(&kr->ca_read);
            kr->pending = wasmos_sys_wasm_fs_request_send(loop,
                                                          &kr->ca_read,
                                                          kr->fs_endpoint,
                                                          reply_ep,
                                                          FS_IPC_READ_PATH_REQ,
                                                          (int32_t)(sizeof(bundle) - 1u),
                                                          (int32_t)KEYRING_CA_BUNDLE_MAX,
                                                          kr->ca_bundle,
                                                          grant,
                                                          0);
            if (!kr->pending) {
                (void)wasmos_xfer_buffer_release(kr->ca_bundle);
                kr->ca_bundle = -1;
                kr->state = keyring_ca_failed(
                    kr, loop, "cannot ask for the bundle", WASMOS_ERR_KEYRING_STAGE);
                break;
            }
            kr->state = KEYRING_CA_READING;
            break;
        }
        case KEYRING_CA_READING: {
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->pending = 0;
            kr->state = KEYRING_REGISTERING;
            /* An FS_IPC_ERROR rejects the future with the code its reply
             * carries; an answer is the bundle's length. */
            int32_t len = rc != 0 ? rc : wasmos_sys_wasm_fs_request_reply(&kr->ca_read)->arg0;
#if KEYRING_CA_READ_FAULTS
            if (kr->ca_tries <= KEYRING_CA_FAULTS) {
                len = WASMOS_ERR_FS_CLIENT_INFLIGHT;
            }
#endif
            if (len < 0) {
                kr->state = keyring_ca_failed(kr, loop, "cannot read the bundle", len);
            } else if (len == 0) {
                keyring_no_ca("the bundle is empty", WASMOS_ERR_KEYRING_NO_CA_ROOTS);
            } else if ((uint32_t)len >= KEYRING_CA_BUNDLE_MAX) {
                keyring_no_ca("the bundle fills the buffer it is read into, so it may be cut",
                              WASMOS_ERR_KEYRING_NO_CA_ROOTS);
            } else if ((rc = keyring_ca_build(kr, (uint32_t)len)) != 0) {
                keyring_no_ca(rc == WASMOS_ERR_KEYRING_NO_CA_ROOTS
                                  ? "the bundle holds no CERTIFICATE block that decodes"
                                  : "cannot build the store",
                              rc);
            }
            (void)wasmos_xfer_buffer_release(kr->ca_bundle);
            kr->ca_bundle = -1;
            break;
        }
        case KEYRING_CA_WAITING:
            rc = wasmos_future_await(&kr->ca_pause, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            loop->poll_timeout_ms = 0;
            loop->on_timeout = NULL;
            loop->timeout_user = NULL;
            kr->state = KEYRING_CA_START;
            break;
        case KEYRING_REGISTERING:
            if (!kr->pending) {
                /* The keys are in force: announce the service, as sysinit's
                 * `wait-svc keyring` waits for. */
                svc_register_desc_t desc;
                memset(&desc, 0, sizeof(desc));
                desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
                desc.service_endpoint = (uint32_t)reply_ep;
                memcpy(desc.name, "keyring", sizeof("keyring"));
                kr->staged = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
                if (kr->staged < 0) {
                    /* wasmos_xfer_stage says only that it failed. */
                    return keyring_fail("cannot stage the service descriptor",
                                        WASMOS_ERR_KEYRING_STAGE);
                }
                wasmos_sys_wasm_ipc_future_init(&kr->ipc, 0, 0);
                kr->pending = wasmos_sys_wasm_ipc_future_send(loop,
                                                              &kr->ipc,
                                                              wasmos_startup_proc_endpoint(),
                                                              reply_ep,
                                                              SVC_IPC_REGISTER_DESC_REQ,
                                                              0,
                                                              (int32_t)sizeof(desc),
                                                              kr->staged,
                                                              0,
                                                              0);
                if (!kr->pending) {
                    (void)wasmos_xfer_buffer_release(kr->staged);
                    return keyring_fail("cannot register the service",
                                        WASMOS_ERR_KEYRING_SVC_REGISTER);
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            (void)wasmos_xfer_buffer_release(kr->staged);
            if (rc != 0 ||
                wasmos_sys_wasm_ipc_future_reply(&kr->ipc)->type != SVC_IPC_REGISTER_RESP) {
                return keyring_fail("the process manager refused the service name",
                                    rc != 0 ? rc : WASMOS_ERR_KEYRING_SVC_REGISTER);
            }
            printf("[keyring] ready, %u key(s) registered\n", (unsigned)kr->trusted);
            wasmos_sys_wasm_ipc_future_init(&kr->ipc, 0, 0);
            kr->pending = wasmos_sys_wasm_ipc_future_send(loop,
                                                          &kr->ipc,
                                                          wasmos_startup_proc_endpoint(),
                                                          reply_ep,
                                                          PROC_IPC_NOTIFY_READY,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0);
            if (!kr->pending) {
                return keyring_fail("cannot report ready", WASMOS_ERR_KEYRING_NOTIFY_READY);
            }
            kr->state = KEYRING_READYING;
            break;
        case KEYRING_READYING:
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->state = KEYRING_IDLE;
            break;
        case KEYRING_IDLE:
            /* The keys stay registered for as long as the process lives; it
             * parks until a request is queued. */
            if (kr->job_count > 0u) {
                keyring_job_t* job = &kr->jobs[kr->job_head];
                kr->written = 0;
                kr->job_status = 0;
                kr->pending = 0;
                kr->fd = -1;
                if (job->kind == KEYRING_JOB_ALLOW || job->kind == KEYRING_JOB_DISALLOW) {
                    /* From the table as it is now: every change taken so far. */
                    memcpy(job->path, KEYRING_ALLOW_FILE, sizeof(KEYRING_ALLOW_FILE));
                    kr->save_len = keyring_allowlist_text(kr);
                    kr->save_data = kr->allow;
                } else {
                    kr->save_len = job->len;
                    kr->save_data = job->data;
                }
                kr->state = job->kind == KEYRING_JOB_REMOVE_KEY ? KEYRING_SAVE_UNLINKING
                                                                : KEYRING_SAVE_OPENING;
                break;
            }
            if (!kr->idle_armed) {
                wasmos_future_init(&kr->idle, &kr->idle_promise);
                kr->idle_armed = 1;
            }
            rc = wasmos_future_await(&kr->idle, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->idle_armed = 0;
            break;
        case KEYRING_SAVE_OPENING: {
            keyring_job_t* job = &kr->jobs[kr->job_head];
            if (!kr->pending) {
                kr->pending = wasmos_sys_wasm_fs_open_async(loop,
                                                            &kr->op,
                                                            kr->fs_endpoint,
                                                            reply_ep,
                                                            job->path,
                                                            O_WRONLY | O_CREAT | O_TRUNC,
                                                            0);
                if (!kr->pending) {
                    kr->fd = -1;
                    kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                    kr->state = KEYRING_SAVE_CLOSING;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            kr->fd = wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            kr->pending = 0;
            if (rc != 0 || kr->fd < 0) {
                kr->fd = -1;
                kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                kr->state = KEYRING_SAVE_CLOSING;
                break;
            }
            kr->state = KEYRING_SAVE_WRITING;
            break;
        }
        case KEYRING_SAVE_WRITING:
            if (!kr->pending) {
                if (kr->written >= kr->save_len) {
                    kr->state = KEYRING_SAVE_CLOSING;
                    break;
                }
                kr->pending = wasmos_sys_wasm_fs_write_async(loop,
                                                             &kr->op,
                                                             kr->fs_endpoint,
                                                             reply_ep,
                                                             kr->fd,
                                                             kr->save_data + kr->written,
                                                             kr->save_len - kr->written,
                                                             0);
                if (!kr->pending) {
                    kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                    kr->state = KEYRING_SAVE_CLOSING;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            got = wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0);
            kr->pending = 0;
            if (rc != 0 || got <= 0) {
                kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                kr->state = KEYRING_SAVE_CLOSING;
                break;
            }
            kr->written += got;
            break;
        case KEYRING_SAVE_UNLINKING:
            if (!kr->pending) {
                kr->pending = wasmos_sys_wasm_fs_unlink_async(
                    loop, &kr->op, kr->fs_endpoint, reply_ep, kr->jobs[kr->job_head].path, 0);
                if (!kr->pending) {
                    kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                    kr->state = KEYRING_SAVE_CLOSING;
                }
                break;
            }
            rc = wasmos_future_await(kr->pending, &value);
            if (rc == WASMOS_WASM_AWAIT_PENDING) {
                return WASMOS_WASM_TASK_YIELDED;
            }
            if (rc != 0 || wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0) < 0) {
                kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
            }
            kr->pending = 0;
            kr->state = KEYRING_SAVE_CLOSING;
            break;
        case KEYRING_SAVE_CLOSING: {
            keyring_job_t* job = &kr->jobs[kr->job_head];
            if (!kr->pending && kr->fd >= 0) {
                kr->pending = wasmos_sys_wasm_fs_close_async(
                    loop, &kr->op, kr->fs_endpoint, reply_ep, kr->fd, 0);
                kr->fd = -1;
                if (kr->pending) {
                    break;
                }
                kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
            } else if (kr->pending) {
                rc = wasmos_future_await(kr->pending, &value);
                if (rc == WASMOS_WASM_AWAIT_PENDING) {
                    return WASMOS_WASM_TASK_YIELDED;
                }
                if (rc != 0 || wasmos_sys_wasm_fs_operation_finish(&kr->op, 0, 0, 0) < 0) {
                    kr->job_status = WASMOS_ERR_KEYRING_PERSIST;
                }
                kr->pending = 0;
            }
            keyring_finish_job(kr, job, kr->job_status);
            kr->job_head = (kr->job_head + 1u) % KEYRING_QUEUE;
            kr->job_count--;
            kr->state = KEYRING_IDLE;
            break;
        }
        }
    }
}

wasmos_sys_wasm_async_config_t wasmos_async_service = {
    .resume = keyring_resume,
    .user = &g_keyring,
};
