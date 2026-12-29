/* keyring_pem.h - the keyring's pure helpers: reading a PEM public key,
 * recognising its algorithm, deriving its key id, picking key files out of a
 * directory listing, reading and writing the package allowlist, and decoding
 * the certificates of a PEM bundle. No IPC and no global state, so they are
 * host-tested (tests/unit/test_keyring_pem.c). */
#ifndef WASMOS_KEYRING_PEM_H
#define WASMOS_KEYRING_PEM_H

#include <stdint.h>

/* Length of a key id: the first 16 bytes of BLAKE2b-256 over the key's DER
 * SubjectPublicKeyInfo (WASMOS_APP_SIG_KEY_ID_LEN in the kernel). */
#define KEYRING_KEY_ID_LEN 16u

/* What a DER SubjectPublicKeyInfo holds. */
#define KEYRING_KEY_UNKNOWN 0
#define KEYRING_KEY_ED25519 1
#define KEYRING_KEY_RSA 2

/* Decode the first "PUBLIC KEY" PEM block in `pem` (`len` bytes, not
 * necessarily NUL-terminated) into its DER bytes at `der`. Returns the DER
 * length, or -1 when there is no complete block, its base64 is malformed, or it
 * does not fit `cap`. */
int32_t keyring_pem_to_der(const char* pem, uint32_t len, uint8_t* der, uint32_t cap);

/* Decode the next "CERTIFICATE" PEM block (RFC 7468, 5) of a bundle (`len`
 * bytes at `pem`, not necessarily NUL-terminated) at or after *pos into its DER
 * bytes at `der`, at most `cap`; with `der` NULL, only measure it. A block ends
 * at the first "-----" marker after its BEGIN line, which must be the END line
 * of the same label. Blocks of any other label ("TRUSTED CERTIFICATE",
 * "PRIVATE KEY", ...) are passed over, well-formed or not. *pos moves past
 * what was looked at, and the walk over a whole bundle is linear in `len`.
 * Returns the DER length (> 0); -1 for a malformed CERTIFICATE block -- no END
 * line before the next marker, an END line of another label, base64 that does
 * not decode or does not fit `cap` -- which the caller skips by calling again;
 * 0 when no CERTIFICATE block is left. A BEGIN line without its END never
 * hides the block after it. */
int32_t keyring_pem_next_cert(const char* pem, uint32_t len, uint32_t* pos, uint8_t* der,
                              uint32_t cap);

/* KEYRING_KEY_ED25519 for the RFC 8410 Ed25519 SubjectPublicKeyInfo (44 bytes,
 * fixed prefix), KEYRING_KEY_RSA for an rsaEncryption one (OID
 * 1.2.840.113549.1.1.1 in the AlgorithmIdentifier), KEYRING_KEY_UNKNOWN
 * otherwise. Recognition only: an RSA key is parsed by mbedTLS where it is
 * used. */
int keyring_der_kind(const uint8_t* der, uint32_t len);

/* The key id of a DER SubjectPublicKeyInfo, as the kernel and the packer derive
 * it. */
void keyring_key_id(const uint8_t* der, uint32_t len, uint8_t id[KEYRING_KEY_ID_LEN]);

/* The next key file in a directory listing -- names separated by '\n', a
 * directory marked by a trailing '/' -- starting at *pos: copies a name ending
 * in ".pem" to `name` (NUL-terminated) and returns 1, skipping directories,
 * other files and names that do not fit `cap`; returns 0 at the end. */
int keyring_listing_next(const char* listing, uint32_t len, uint32_t* pos, char* name,
                         uint32_t cap);

/* Length of a package digest on the allowlist (SHA-512 of the whole package
 * file, WASMOS_APP_PACKAGE_HASH_LEN in the kernel), and the longest package path
 * recorded beside one. */
#define KEYRING_DIGEST_LEN 64u
#define KEYRING_ALLOW_PATH_MAX 128u
/* The longest allowlist line: the digest in hex, a space, the path, '\n'. */
#define KEYRING_ALLOW_LINE_MAX (2u * KEYRING_DIGEST_LEN + 1u + KEYRING_ALLOW_PATH_MAX + 1u)

/* The next digest of an allowlist (allow.lst) starting at *pos: each line is a
 * digest as 128 hex digits, optionally followed by a space or tab and the package
 * it was taken from. Blank lines and lines starting with '#' are skipped. Returns
 * 1 with the digest in `digest` and the package path in `path` (NUL-terminated,
 * empty when the line names none, cut to `path_cap` - 1 bytes), 0 at the end, or
 * -1 for a line that is none of these (*pos is past it either way, so the caller
 * may go on). */
int keyring_allow_next(const char* text, uint32_t len, uint32_t* pos,
                       uint8_t digest[KEYRING_DIGEST_LEN], char* path, uint32_t path_cap);

/* Whether the `hex_len` hex digits at `hex` (either case) start the hex form of
 * `bytes` (`bytes_len` bytes): 1 when they do, 0 when they do not, -1 when they
 * cannot name an id -- fewer than 8 digits, more than 2 * bytes_len, or a
 * character that is not a hex digit. */
int keyring_hex_prefix_match(const char* hex, uint32_t hex_len, const uint8_t* bytes,
                             uint32_t bytes_len);

/* The allowlist line for `digest` taken from the package at `path` (`path_len`
 * bytes, not NUL-terminated; a control character in it is written as '?', so the
 * line stays one line), written to `out` with a final '\n' and no NUL. Returns its
 * length, or -1 when the path is longer than KEYRING_ALLOW_PATH_MAX or the line
 * does not fit `cap`. */
int32_t keyring_allow_line(const uint8_t digest[KEYRING_DIGEST_LEN], const char* path,
                           uint32_t path_len, char* out, uint32_t cap);

/* A file name for a key added at run time, in the keyring directory: variant 0 is
 * the first 4 bytes of its id as 8 hex digits and ".pem"; variant n (1 to
 * KEYRING_KEY_FILE_VARIANTS - 1) replaces the eighth character with a letter
 * that is no hex digit, for a key whose first name another key's file holds.
 * Every variant is an 8.3 name, which every FAT driver creates. `out` receives 13
 * bytes, the NUL included. */
#define KEYRING_KEY_FILE_VARIANTS 21u
void keyring_key_file_name(const uint8_t id[KEYRING_KEY_ID_LEN], uint32_t variant, char out[13]);

/* The lines of an allowlist (allow.lst, `len` bytes) the keyring does not own --
 * comments and lines that hold no digest -- copied to `out` with a '\n' each,
 * so a rewrite of the file keeps them. Blank lines and digest lines are left
 * out. Returns the bytes written; a line that does not fit `cap` is dropped. */
uint32_t keyring_allow_kept(const char* text, uint32_t len, char* out, uint32_t cap);

/* How much of a directory listing to read: all `len` bytes when the listing is
 * whole, and when it was cut short (`cut`), only up to and including its last
 * '\n' -- the entry after it may be a longer name cut in mid-word, which must
 * not be taken for another file ("vendor.pem.revoked" cut to "vendor.pem"). */
uint32_t keyring_listing_usable(const char* listing, uint32_t len, int cut);

/* What one chunk of the directory listing leaves to do. The listing is read
 * into a buffer of `cap` bytes, of which *held are filled; a chunk is either
 * answered, with `bytes` written after *held and `next` the cursor to go on
 * from (0 once the directory is listed to its end; abi/opcodes.yaml,
 * FS_IPC_READDIR_REQ), or refused because the room left takes not even the
 * next line (`span_refused`, WASMOS_ERR_FS_SPAN_TOO_SMALL). An answered chunk
 * adds its bytes to *held. */
enum {
    KEYRING_LISTING_MORE = 0, /* ask for the chunk at `next` */
    KEYRING_LISTING_WHOLE,    /* the listing is complete */
    KEYRING_LISTING_CUT,      /* the buffer is full: the rest is not read */
    KEYRING_LISTING_BAD,      /* no line fits at all, or the answer is out of range */
};
int keyring_listing_chunk(int span_refused, int32_t bytes, int32_t next, uint32_t cap,
                          uint32_t* held);

#endif /* WASMOS_KEYRING_PEM_H */
