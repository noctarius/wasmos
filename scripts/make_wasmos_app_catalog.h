/* make_wasmos_app_catalog.h - make_wasmos_app --catalog: the build's signed app
 * catalog (src/drivers/include/wasmos_signed_file_format.h,
 * docs/architecture/13-runtime-and-packaging.md, "Signed Files"). */
#ifndef WASMOS_MAKE_WASMOS_APP_CATALOG_H
#define WASMOS_MAKE_WASMOS_APP_CATALOG_H

#include <stdint.h>

/* The Ed25519 key pair a seed file names (make_wasmos_app.c load_key_pair):
 * 0, or -1 after printing why. */
typedef int (*wap_catalog_load_seed_fn)(const char* seed_path, uint8_t secret[64], uint8_t pub[32]);

/* The arguments after --catalog:
 *
 *   --sign <system seed.hex> [--key <public key.pem>]... [--dir <abs dir>]...
 *   [--entry <abs path>=<file>]... --out <file>
 *
 * Writes a WASMOS_SIGNED_FILE_KIND_APP_CATALOG signed file to <file>, signed
 * with the system seed's Ed25519 key: the --dir directories, and for each
 * --entry the package <file> as it will be installed at <abs path> -- its
 * size, the key id its signature names, its prefix (every byte through the end
 * of its asset table, or none for a package without assets) and its trust,
 * decided as the kernel decides it with exactly the system key and the --key
 * keys (the keys the build installs for the keyring): SYSTEM for an Ed25519
 * signature by the system key that verifies, PUBLISHER for one by a --key key
 * of the signature's algorithm that verifies, UNSIGNED without a signature,
 * INVALID otherwise. Directories and entries are sorted bytewise, so the same
 * inputs give the same bytes. Every entry's path must lie directly in one of
 * the directories. Returns 0, or 1 after printing why. */
int wap_catalog_main(int argc, char** argv, wap_catalog_load_seed_fn load_seed);

#endif /* WASMOS_MAKE_WASMOS_APP_CATALOG_H */
