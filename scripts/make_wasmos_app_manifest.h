/* make_wasmos_app_manifest.h - the app manifest and the asset table of a .wap,
 * built by the packer from a linker manifest's [app] tables.
 *
 * The manifest's TOML ([app], [[app.document]], [[app.launcher]]) becomes the
 * package's app.manifest asset: a CBOR map in the restricted, deterministic
 * encoding docs/architecture/13-runtime-and-packaging.md ("App Manifest")
 * specifies. Every icon the manifest names is packed as an asset of its own and
 * referred to from the CBOR by its asset name. */
#ifndef MAKE_WASMOS_APP_MANIFEST_H
#define MAKE_WASMOS_APP_MANIFEST_H

#include <stddef.h>
#include <stdint.h>

/* The asset table of one package, serialized: `bytes` holds exactly the records
 * the header's asset_count / asset_size describe. Empty (count 0, size 0, bytes
 * NULL) for a manifest without an [app] table. */
typedef struct {
    uint8_t* bytes;
    uint32_t size;
    uint32_t count;
} wap_assets_t;

/* Reads the [app] tables of the linker manifest at `path` and builds its asset
 * table: app.manifest first, then each distinct icon file in the order the
 * manifest names them (paths are relative to the manifest's directory). Fails,
 * after a message naming the file and the problem, on an unknown key, a value of
 * the wrong type, a missing required key, an icon that cannot be read or has an
 * unknown extension, or a table over the format's bounds. Returns 0 with *out
 * filled (free it with wap_assets_free), or -1. */
int wap_assets_build(const char* path, wap_assets_t* out);

void wap_assets_free(wap_assets_t* assets);

/* Encodes the [app] tables of the manifest at `path` as the app.manifest CBOR
 * only, into a malloc'd buffer (*out, *out_len), for --print-app-manifest.
 * Returns 0, 1 when the manifest has no [app] table (*out NULL), or -1. */
int wap_app_manifest_encode(const char* path, uint8_t** out, size_t* out_len);

/* Convert the SVG icon `in` to the TinyVG document `out`, refusing what the
 * packer refuses in an SVG icon and what TinyVG draws differently
 * (src/shared/tinyvg/tinyvg.h), with the reason on stderr. For icons a build
 * compiles in rather than packs (--svg2tvg). Returns 0 or 1. */
int wap_svg_to_tvg(const char* in, const char* out);

#endif
