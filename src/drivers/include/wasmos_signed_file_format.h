/* wasmos_signed_file_format.h - the on-wire layout of a WASMOS signed file, and
 * of the one payload kind it carries today, the app catalog.
 *
 * The single definition of the container's bytes, shared by everything that
 * writes or reads one: the packer (scripts/make_wasmos_app.c --catalog, built
 * for the host), the kernel's verifier (src/kernel/wasmos_app.c,
 * wasmos_signed_file_verify), the app registry's catalog reader
 * (src/services/appreg/appreg_catalog.c) and the host tests. Depends on
 * <stdint.h> only. docs/architecture/13-runtime-and-packaging.md ("Signed
 * Files") owns the contract; this header is its byte layout.
 *
 * A signed file is, in this order:
 *
 *   wasmos_signed_file_header_t
 *   payload_size bytes of payload             (its layout is the kind's)
 *   the signature record, if signature_size != 0: exactly a package's
 *   (wasmos_wap_format.h, WASMOS_APP_SIG_*): u16 algorithm, u16 signature
 *   length, the 16-byte key id, the signature over every byte before the
 *   record
 *
 * and nothing else: the three parts add up to the file's size. Every field is
 * little-endian and every record packed. */
#ifndef WASMOS_SIGNED_FILE_FORMAT_H
#define WASMOS_SIGNED_FILE_FORMAT_H

#include <stdint.h>

/* First 8 bytes of every signed file, compared byte for byte (not
 * NUL-terminated). */
#define WASMOS_SIGNED_FILE_MAGIC "WASMOSSF"
#define WASMOS_SIGNED_FILE_MAGIC_LEN 8u
/* The container version a writer writes and a reader accepts; it is bound to
 * header_size == sizeof(wasmos_signed_file_header_t). */
#define WASMOS_SIGNED_FILE_VERSION 1u

/* What the payload is. A reader names the kind it expects and refuses any
 * other, so a file signed as one kind is never read as another. */
#define WASMOS_SIGNED_FILE_KIND_APP_CATALOG 1u

/* The largest payload a reader accepts: what one transfer buffer can carry
 * (XFER_TRANSFER_MAX_SIZE, docs/architecture/12-dma-transfers.md), which is how
 * the process manager hands the verified payload over. */
#define WASMOS_SIGNED_FILE_MAX_PAYLOAD (16u << 20)

typedef struct __attribute__((packed)) {
    char magic[WASMOS_SIGNED_FILE_MAGIC_LEN]; /* WASMOS_SIGNED_FILE_MAGIC */
    uint16_t version;                         /* WASMOS_SIGNED_FILE_VERSION */
    uint16_t header_size;                     /* sizeof(wasmos_signed_file_header_t) */
    uint32_t kind;                            /* WASMOS_SIGNED_FILE_KIND_* */
    uint32_t payload_size;
    /* The trailing signature record's length in bytes, 0 for an unsigned
     * file. */
    uint32_t signature_size;
} wasmos_signed_file_header_t;

/* ---- the app catalog (WASMOS_SIGNED_FILE_KIND_APP_CATALOG) ----------------
 *
 * The packages a build installs in the directories of APP_PATH, as the build
 * judged them, so the app registry can list them at boot without reading or
 * verifying each (docs/architecture/23-cli-and-user-space.md, "App
 * Registry"). The payload is, in this order:
 *
 *   wasmos_app_catalog_header_t
 *   dir_count x (u16 length, that many bytes): the absolute directories the
 *       catalog covers, without a trailing '/'
 *   entry_count x (wasmos_app_catalog_entry_t, path_len path bytes, then
 *       prefix_len prefix bytes)
 *
 * and nothing after the last entry. An entry's path is the absolute path of a
 * package inside one of the covered directories (e.g. /examples/apps/doom.wap),
 * sorted bytewise; its prefix is the package's bytes from offset 0 through the
 * end of its asset table (asset_offset + asset_size): the header, the
 * capability records and the assets, which is what the registry reads of a
 * package it lists. A package without assets carries no app manifest, is never
 * listed, and has prefix_len 0. */
#define WASMOS_APP_CATALOG_VERSION 1u

/* Reader limits. A catalog over any of them is malformed. */
#define WASMOS_APP_CATALOG_MAX_DIRS 16u
#define WASMOS_APP_CATALOG_MAX_ENTRIES 4096u
/* A path or directory, in bytes, the longest path a spawn accepts
 * (SPAWN_WATCH_PATH_MAX). */
#define WASMOS_APP_CATALOG_MAX_PATH 255u
/* A prefix: the asset table starts within WASMOS_APP_MAX_ASSET_BYTES of the
 * start of the package and is at most that long (wasmos_wap_format.h). */
#define WASMOS_APP_CATALOG_MAX_PREFIX (2u << 20)

typedef struct __attribute__((packed)) {
    uint32_t version; /* WASMOS_APP_CATALOG_VERSION */
    uint32_t dir_count;
    uint32_t entry_count;
    uint32_t reserved0; /* 0 */
} wasmos_app_catalog_header_t;

typedef struct __attribute__((packed)) {
    uint16_t path_len;
    uint16_t reserved0; /* 0 */
    uint32_t size;      /* the package's size in bytes */
    /* How far the build trusts the package (APP_TRUST_SYSTEM, _PUBLISHER,
     * _UNSIGNED or _INVALID), decided as the kernel decides it with the keys
     * the build installs; never APP_TRUST_ALLOWED, which is run-time state. */
    uint32_t trust;
    /* The key id the package's signature record names; zero when unsigned. */
    uint8_t key_id[16];
    uint32_t prefix_len;
} wasmos_app_catalog_entry_t;

#endif /* WASMOS_SIGNED_FILE_FORMAT_H */
