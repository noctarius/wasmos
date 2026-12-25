/* make_wasmos_app_catalog.c - see make_wasmos_app_catalog.h. */
#include "make_wasmos_app_catalog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "monocypher-ed25519.h"
#include "monocypher.h"

#include "mbedtls/pem.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha512.h"

#include "wasmos_signed_file_format.h"
#include "wasmos_wap_format.h"

/* APP_TRUST_* (abi/constants.yaml), which the packer does not include. */
#define TRUST_UNSIGNED 0u
#define TRUST_SYSTEM 1u
#define TRUST_PUBLISHER 2u
#define TRUST_INVALID 3u

#define KEY_ID_LEN WASMOS_APP_SIG_KEY_ID_LEN
#define SIG_RECORD_LEN (WASMOS_APP_SIG_HEAD_LEN + WASMOS_APP_SIG_ED25519_LEN)

static const uint8_t ED25519_SPKI_PREFIX[12] = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

/* A key the build installs for the keyring: its DER SubjectPublicKeyInfo, id
 * and the signature algorithm it verifies (WASMOS_APP_SIG_ALG_*). */
typedef struct {
    uint8_t* der;
    size_t der_len;
    uint8_t id[KEY_ID_LEN];
    uint16_t alg;
} catalog_key_t;

typedef struct {
    char* path; /* where it is installed, absolute */
    uint32_t size;
    uint32_t trust;
    uint8_t key_id[KEY_ID_LEN];
    uint8_t* prefix; /* the package's first prefix_len bytes, owned */
    uint32_t prefix_len;
} catalog_entry_t;

static void key_id_of(const uint8_t* der, size_t len, uint8_t id[KEY_ID_LEN]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof(hash), der, len);
    memcpy(id, hash, KEY_ID_LEN);
}

static uint8_t* read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) {
        perror(path);
        if (f)
            fclose(f);
        return NULL;
    }
    const long size = ftell(f);
    uint8_t* data = size >= 0 ? (uint8_t*)malloc((size_t)size + 1u) : NULL;
    const int ok =
        data && fseek(f, 0, SEEK_SET) == 0 && fread(data, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!ok) {
        fprintf(stderr, "%s: cannot read\n", path);
        free(data);
        return NULL;
    }
    data[size] = 0; /* a PEM file is read as text */
    *len = (size_t)size;
    return data;
}

/* The key in the PEM "PUBLIC KEY" file at `path`, as the kernel's keyring
 * registration judges it (src/kernel/wasmos_app.c, wasmos_app_key_alg): the
 * RFC 8410 Ed25519 form, or an RSA key of 2048 to 4096 bits. 0, or -1. */
static int key_load(const char* path, catalog_key_t* key) {
    size_t len = 0, used = 0;
    uint8_t* text = read_file(path, &len);
    if (!text)
        return -1;
    mbedtls_pem_context pem;
    mbedtls_pem_init(&pem);
    const int rc = mbedtls_pem_read_buffer(
        &pem, "-----BEGIN PUBLIC KEY-----", "-----END PUBLIC KEY-----", text, NULL, 0, &used);
    free(text);
    size_t der_len = 0;
    const unsigned char* der = rc == 0 ? mbedtls_pem_get_buffer(&pem, &der_len) : NULL;
    if (!der || der_len == 0) {
        mbedtls_pem_free(&pem);
        fprintf(stderr, "%s: not a PEM public key\n", path);
        return -1;
    }
    key->der = (uint8_t*)malloc(der_len);
    if (!key->der) {
        mbedtls_pem_free(&pem);
        return -1;
    }
    memcpy(key->der, der, der_len);
    key->der_len = der_len;
    mbedtls_pem_free(&pem);
    key_id_of(key->der, key->der_len, key->id);
    key->alg = 0;
    if (key->der_len == sizeof(ED25519_SPKI_PREFIX) + 32u &&
        memcmp(key->der, ED25519_SPKI_PREFIX, sizeof(ED25519_SPKI_PREFIX)) == 0) {
        key->alg = WASMOS_APP_SIG_ALG_ED25519;
        return 0;
    }
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    if (mbedtls_pk_parse_public_key(&pk, key->der, key->der_len) == 0 &&
        mbedtls_pk_get_type(&pk) == MBEDTLS_PK_RSA && mbedtls_pk_get_bitlen(&pk) >= 2048u &&
        mbedtls_pk_get_bitlen(&pk) <= 4096u)
        key->alg = WASMOS_APP_SIG_ALG_RSA_PSS_SHA512;
    mbedtls_pk_free(&pk);
    if (key->alg == 0) {
        fprintf(stderr, "%s: a key the kernel does not take\n", path);
        free(key->der);
        key->der = NULL;
        return -1;
    }
    return 0;
}

/* 1 when the RSASSA-PSS signature `sig` (SHA-512 as hash and MGF1, any salt
 * length) over the SHA-512 digest of `data` verifies against the RSA key `der`,
 * as the kernel checks it (wasmos_sig_rsa_pss_verifies). */
static int rsa_pss_verifies(const uint8_t* der, size_t der_len, const uint8_t* data, size_t len,
                            const uint8_t* sig, size_t sig_len) {
    uint8_t digest[64];
    if (mbedtls_sha512(data, len, digest, 0) != 0)
        return 0;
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
                                   sig,
                                   sig_len) == 0;
    }
    mbedtls_pk_free(&pk);
    return ok;
}

/* The trust the kernel gives package `data` (`len` bytes) with the system key
 * `system_pub` and `keys` registered, without the allowlist (wasmos_app_verify
 * in src/kernel/wasmos_app.c); the key id its record names into `key_id`. A
 * record that does not parse -- one the kernel's parser refuses with the whole
 * package -- is INVALID. */
static uint32_t package_trust(const uint8_t* data, size_t len, const uint8_t system_pub[32],
                              const uint8_t system_id[KEY_ID_LEN], const catalog_key_t* keys,
                              uint32_t key_count, uint8_t key_id[KEY_ID_LEN]) {
    wasmos_app_header_t hdr;
    memset(key_id, 0, KEY_ID_LEN);
    if (len < 8u + 2u + 2u)
        return TRUST_INVALID;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(&hdr, data, len < sizeof(hdr) ? len : sizeof(hdr));
    if (memcmp(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN) != 0 ||
        wasmos_app_header_size(hdr.version) == 0u || len < hdr.header_size)
        return TRUST_INVALID;
    if (hdr.signature_size == 0u)
        return TRUST_UNSIGNED;
    if (hdr.signature_size < WASMOS_APP_SIG_HEAD_LEN || hdr.signature_size > len)
        return TRUST_INVALID;
    const size_t signed_size = len - hdr.signature_size;
    const uint8_t* rec = data + signed_size;
    const uint16_t alg = (uint16_t)(rec[0] | (rec[1] << 8));
    const uint16_t sig_len = (uint16_t)(rec[2] | (rec[3] << 8));
    memcpy(key_id, rec + 4, KEY_ID_LEN);
    const uint8_t* sig = rec + WASMOS_APP_SIG_HEAD_LEN;
    if (WASMOS_APP_SIG_HEAD_LEN + (uint32_t)sig_len != hdr.signature_size)
        return TRUST_INVALID;
    if (alg == WASMOS_APP_SIG_ALG_ED25519 && sig_len != WASMOS_APP_SIG_ED25519_LEN)
        return TRUST_INVALID;
    if (alg == WASMOS_APP_SIG_ALG_RSA_PSS_SHA512 &&
        (sig_len < WASMOS_APP_SIG_RSA_MIN_LEN || sig_len > WASMOS_APP_SIG_RSA_MAX_LEN))
        return TRUST_INVALID;
    if (alg == WASMOS_APP_SIG_ALG_ED25519 && memcmp(key_id, system_id, KEY_ID_LEN) == 0)
        return crypto_ed25519_check(sig, system_pub, data, signed_size) == 0 ? TRUST_SYSTEM
                                                                             : TRUST_INVALID;
    for (uint32_t i = 0; i < key_count; ++i) {
        const catalog_key_t* k = &keys[i];
        if (memcmp(k->id, key_id, KEY_ID_LEN) != 0)
            continue;
        if (k->alg != alg)
            return TRUST_INVALID;
        const int ok = alg == WASMOS_APP_SIG_ALG_ED25519
                           ? crypto_ed25519_check(
                                 sig, k->der + sizeof(ED25519_SPKI_PREFIX), data, signed_size) == 0
                           : rsa_pss_verifies(k->der, k->der_len, data, signed_size, sig, sig_len);
        return ok ? TRUST_PUBLISHER : TRUST_INVALID;
    }
    return TRUST_INVALID;
}

/* How many leading bytes of package `data` the registry reads to list it --
 * through the end of its asset table -- with the bounds the registry's scan
 * applies (src/services/workbench/app_scan.c); 0 for a package without assets
 * or one it would not read. */
static uint32_t package_prefix(const uint8_t* data, size_t len) {
    wasmos_app_header_t hdr;
    if (len < sizeof(hdr))
        return 0;
    memcpy(&hdr, data, sizeof(hdr));
    if (memcmp(hdr.magic, WASMOS_APP_MAGIC, WASMOS_APP_MAGIC_LEN) != 0 ||
        wasmos_app_header_size(hdr.version) == 0u || hdr.asset_count == 0u ||
        hdr.asset_offset > WASMOS_APP_MAX_ASSET_BYTES ||
        hdr.asset_size > WASMOS_APP_MAX_ASSET_BYTES)
        return 0;
    const uint64_t end = (uint64_t)hdr.asset_offset + hdr.asset_size;
    return end <= len && end <= WASMOS_APP_CATALOG_MAX_PREFIX ? (uint32_t)end : 0u;
}

static int cmp_str(const void* a, const void* b) {
    return strcmp(*(char* const*)a, *(char* const*)b);
}

static int cmp_entry(const void* a, const void* b) {
    return strcmp(((const catalog_entry_t*)a)->path, ((const catalog_entry_t*)b)->path);
}

/* Growable byte buffer the payload is built in. */
typedef struct {
    uint8_t* data;
    size_t len, cap;
} bytes_t;

static int put(bytes_t* b, const void* src, size_t len) {
    if (b->len + len > b->cap) {
        size_t cap = b->cap ? b->cap : 4096u;
        while (cap < b->len + len)
            cap *= 2u;
        uint8_t* grown = (uint8_t*)realloc(b->data, cap);
        if (!grown)
            return -1;
        b->data = grown;
        b->cap = cap;
    }
    memcpy(b->data + b->len, src, len);
    b->len += len;
    return 0;
}

static int put_u16(bytes_t* b, uint16_t v) {
    const uint8_t le[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    return put(b, le, sizeof(le));
}

/* `path` lies directly in `dir` (one more component, no '/' in it). */
static int path_in_dir(const char* path, const char* dir) {
    const size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && path[n] == '/' && path[n + 1] != '\0' &&
           strchr(path + n + 1, '/') == NULL;
}

/* A directory or path the catalog can carry: absolute, no trailing '/', at
 * most WASMOS_APP_CATALOG_MAX_PATH bytes. */
static int path_ok(const char* p) {
    const size_t n = strlen(p);
    return n >= 2u && p[0] == '/' && p[n - 1] != '/' && n <= WASMOS_APP_CATALOG_MAX_PATH;
}

int wap_catalog_main(int argc, char** argv, wap_catalog_load_seed_fn load_seed) {
    const char* seed_path = NULL;
    const char* out_path = NULL;
    char** dirs = (char**)calloc((size_t)argc + 1u, sizeof(char*));
    catalog_key_t* keys = (catalog_key_t*)calloc((size_t)argc + 1u, sizeof(*keys));
    catalog_entry_t* entries = (catalog_entry_t*)calloc((size_t)argc + 1u, sizeof(*entries));
    uint32_t dir_count = 0, key_count = 0, entry_count = 0;
    const char** entry_files = (const char**)calloc((size_t)argc + 1u, sizeof(char*));
    bytes_t payload = {0};
    int rc = 1;
    if (!dirs || !keys || !entries || !entry_files)
        goto out;
    for (int i = 0; i < argc; ++i) {
        const char* opt = argv[i];
        if (i + 1 >= argc) {
            fprintf(stderr, "--catalog: %s needs a value\n", opt);
            goto out;
        }
        const char* val = argv[++i];
        if (strcmp(opt, "--sign") == 0) {
            seed_path = val;
        } else if (strcmp(opt, "--out") == 0) {
            out_path = val;
        } else if (strcmp(opt, "--key") == 0) {
            if (key_load(val, &keys[key_count]) != 0)
                goto out;
            key_count++;
        } else if (strcmp(opt, "--dir") == 0) {
            if (!path_ok(val)) {
                fprintf(stderr, "--catalog: --dir %s is not an absolute directory\n", val);
                goto out;
            }
            dirs[dir_count++] = (char*)val;
        } else if (strcmp(opt, "--entry") == 0) {
            const char* eq = strchr(val, '=');
            if (!eq || eq == val || eq[1] == '\0') {
                fprintf(stderr, "--catalog: --entry %s is not <path>=<file>\n", val);
                goto out;
            }
            entries[entry_count].path = strndup(val, (size_t)(eq - val));
            if (!entries[entry_count].path)
                goto out;
            entry_files[entry_count++] = eq + 1;
        } else {
            fprintf(stderr, "--catalog: unknown option %s\n", opt);
            goto out;
        }
    }
    if (!seed_path || !out_path) {
        fprintf(stderr, "--catalog needs --sign and --out\n");
        goto out;
    }
    if (dir_count > WASMOS_APP_CATALOG_MAX_DIRS || entry_count > WASMOS_APP_CATALOG_MAX_ENTRIES) {
        fprintf(stderr, "--catalog: more directories or entries than a reader takes\n");
        goto out;
    }
    uint8_t secret[64], pub[32], system_der[44], system_id[KEY_ID_LEN];
    if (load_seed(seed_path, secret, pub) != 0)
        goto out;
    memcpy(system_der, ED25519_SPKI_PREFIX, sizeof(ED25519_SPKI_PREFIX));
    memcpy(system_der + sizeof(ED25519_SPKI_PREFIX), pub, sizeof(pub));
    key_id_of(system_der, sizeof(system_der), system_id);

    for (uint32_t i = 0; i < entry_count; ++i) {
        catalog_entry_t* e = &entries[i];
        int covered = 0;
        for (uint32_t d = 0; d < dir_count && !covered; ++d)
            covered = path_in_dir(e->path, dirs[d]);
        if (!path_ok(e->path) || !covered) {
            fprintf(stderr, "--catalog: %s lies in no --dir\n", e->path);
            goto wipe;
        }
        size_t len = 0;
        uint8_t* data = read_file(entry_files[i], &len);
        if (!data)
            goto wipe;
        if (len > 0xFFFFFFFFu) {
            free(data);
            fprintf(stderr, "%s: too large\n", entry_files[i]);
            goto wipe;
        }
        e->size = (uint32_t)len;
        e->trust = package_trust(data, len, pub, system_id, keys, key_count, e->key_id);
        e->prefix_len = package_prefix(data, len);
        e->prefix = data; /* the first prefix_len bytes are used */
    }
    qsort(dirs, dir_count, sizeof(char*), cmp_str);
    qsort(entries, entry_count, sizeof(*entries), cmp_entry);
    for (uint32_t i = 1; i < entry_count; ++i)
        if (strcmp(entries[i - 1].path, entries[i].path) == 0) {
            fprintf(stderr, "--catalog: %s named twice\n", entries[i].path);
            goto wipe;
        }

    wasmos_app_catalog_header_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.version = WASMOS_APP_CATALOG_VERSION;
    ch.dir_count = dir_count;
    ch.entry_count = entry_count;
    if (put(&payload, &ch, sizeof(ch)) != 0)
        goto wipe;
    for (uint32_t d = 0; d < dir_count; ++d) {
        const size_t n = strlen(dirs[d]);
        if (put_u16(&payload, (uint16_t)n) != 0 || put(&payload, dirs[d], n) != 0)
            goto wipe;
    }
    for (uint32_t i = 0; i < entry_count; ++i) {
        const catalog_entry_t* e = &entries[i];
        wasmos_app_catalog_entry_t r;
        memset(&r, 0, sizeof(r));
        r.path_len = (uint16_t)strlen(e->path);
        r.size = e->size;
        r.trust = e->trust;
        memcpy(r.key_id, e->key_id, KEY_ID_LEN);
        r.prefix_len = e->prefix_len;
        if (put(&payload, &r, sizeof(r)) != 0 || put(&payload, e->path, r.path_len) != 0 ||
            put(&payload, e->prefix, e->prefix_len) != 0)
            goto wipe;
    }
    if (payload.len > WASMOS_SIGNED_FILE_MAX_PAYLOAD) {
        fprintf(stderr, "--catalog: the catalog is larger than a reader takes\n");
        goto wipe;
    }

    wasmos_signed_file_header_t sh;
    memset(&sh, 0, sizeof(sh));
    memcpy(sh.magic, WASMOS_SIGNED_FILE_MAGIC, WASMOS_SIGNED_FILE_MAGIC_LEN);
    sh.version = WASMOS_SIGNED_FILE_VERSION;
    sh.header_size = (uint16_t)sizeof(sh);
    sh.kind = WASMOS_SIGNED_FILE_KIND_APP_CATALOG;
    sh.payload_size = (uint32_t)payload.len;
    sh.signature_size = SIG_RECORD_LEN;
    bytes_t file = {0};
    if (put(&file, &sh, sizeof(sh)) != 0 || put(&file, payload.data, payload.len) != 0) {
        free(file.data);
        goto wipe;
    }
    uint8_t record[SIG_RECORD_LEN];
    record[0] = (uint8_t)WASMOS_APP_SIG_ALG_ED25519;
    record[1] = 0;
    record[2] = (uint8_t)WASMOS_APP_SIG_ED25519_LEN;
    record[3] = 0;
    memcpy(record + 4, system_id, KEY_ID_LEN);
    crypto_ed25519_sign(record + WASMOS_APP_SIG_HEAD_LEN, secret, file.data, file.len);
    FILE* f = fopen(out_path, "wb");
    int ok = f && fwrite(file.data, 1, file.len, f) == file.len &&
             fwrite(record, 1, sizeof(record), f) == sizeof(record);
    if (f)
        ok &= fclose(f) == 0;
    free(file.data);
    if (!ok) {
        fprintf(stderr, "%s: cannot write\n", out_path);
        remove(out_path);
        goto wipe;
    }
    rc = 0;
wipe:
    crypto_wipe(secret, sizeof(secret));
out:
    for (uint32_t i = 0; i < key_count; ++i)
        free(keys[i].der);
    for (uint32_t i = 0; i < entry_count; ++i) {
        free(entries[i].path);
        free(entries[i].prefix);
    }
    free(keys);
    free(entries);
    free(entry_files);
    free(dirs);
    free(payload.data);
    return rc;
}
