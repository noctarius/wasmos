"""Top-level manifest: host tools, then components in dependency order.

Exports flow downward: a manifest may read what an earlier one published in
b.exports, so the subdir order below is the dependency order."""

import os
from pathlib import Path

import mbedtls_modules
from wasmos_rules import cargo_vendor, cargo_vendor_link, install


def build(b):
    host = b.toolchain("host")
    # Monocypher (libs/monocypher, a subtree): Ed25519 for signing packages.
    # TinyCBOR (libs/tinycbor, a subtree): the app manifest's CBOR, encoded by
    # the packer and read by guests through libcbor (wasmos/wap_meta.h). Only the
    # parser, encoder and validator are built; src/shared/tinycbor holds the two
    # headers its own CMake build would generate.
    cbor = b.root / "libs/tinycbor/src"
    b.exports["tinycbor"] = {
        "sources": [
            cbor / "cborparser.c",
            cbor / "cborencoder.c",
            cbor / "cborencoder_close_container_checked.c",
            cbor / "cborvalidation.c",
            cbor / "cborerrorstrings.c",
        ],
        # The manifest subset has no floats, so TinyCBOR is built without
        # floating point everywhere (it then reports a float as an unsupported
        # type): the packer, the host tests and guests decode alike, and guests
        # need no libm.
        "include": [
            f"-I{cbor}",
            f"-I{b.root / 'src/shared/tinycbor'}",
            "-DCBOR_NO_FLOATING_POINT",
            # TinyCBOR's validator recurses once per nested container before
            # anything else looks at the input; bounded here to the manifest
            # subset's depth (WASMOS_CBOR_MAX_DEPTH + 1, as TinyCBOR counts the
            # top level), so a deeply nested manifest cannot exhaust a guest's
            # stack. wap_meta.c refuses to build without it.
            "-DCBOR_PARSER_MAX_RECURSIONS=9",
        ],
    }
    # nanosvg (libs/nanosvg, a subtree, header-only): SVG icons. Compiled once,
    # from src/shared/nanosvg/nanosvg_impl.c, into the packer (which validates
    # every SVG asset with it) and the SDK's libnanosvg.a (libui's SVG icons).
    b.exports["nanosvg"] = {
        "sources": [b.root / "src/shared/nanosvg/nanosvg_impl.c"],
        "include": [f"-I{b.root / 'libs/nanosvg/src'}"],
    }
    # TinyVG (src/shared/tinyvg, our own, over nanosvg's image): icons. The
    # packer validates TinyVG assets and converts SVG icons with it; the SDK's
    # libtinyvg.a lets libui draw them.
    b.exports["tinyvg"] = {
        "sources": [
            b.root / "src/shared/tinyvg/tinyvg_decode.c",
            b.root / "src/shared/tinyvg/tinyvg_encode.c",
        ],
        "include": [f"-I{b.root / 'src/shared/tinyvg'}", f"-I{b.root / 'libs/nanosvg/src'}"],
    }
    mono = b.root / "libs/monocypher/src"
    b.exports["monocypher"] = {
        "sources": [mono / "monocypher.c", mono / "optional/monocypher-ed25519.c"],
        "include": [f"-I{mono}", f"-I{mono / 'optional'}"],
    }
    # mbedTLS (libs/mbedtls, a subtree), the subset in
    # scripts/packer_mbedtls_config.h: RSA-PSS package signing and RSA key files.
    mbed = b.root / "libs/mbedtls"
    packer_mbedtls = mbedtls_modules.sources(b.root, mbedtls_modules.PACKER)
    packer_mbedtls_flags = [
        f"-I{mbed / 'include'}",
        f"-I{b.root / 'scripts'}",
        '-DMBEDTLS_CONFIG_FILE="packer_mbedtls_config.h"',
    ]
    packer = host.link(
        "make_wasmos_app",
        host.compile(
            [
                b.src("scripts/make_wasmos_app.c"),
                b.src("scripts/make_wasmos_app_manifest.c"),
                b.src("scripts/make_wasmos_app_rsa.c"),
                b.src("scripts/make_wasmos_app_catalog.c"),
                b.src("scripts/make_wasmos_app_needed.c"),
                # The kernel's validator of a native payload (--native).
                b.src("src/kernel/native_lib.c"),
                *b.exports["monocypher"]["sources"],
                *b.exports["tinycbor"]["sources"],
                *b.exports["nanosvg"]["sources"],
                *b.exports["tinyvg"]["sources"],
            ],
            # The .wap layout (wasmos_wap_format.h) is shared with the kernel.
            flags=b.exports["monocypher"]["include"]
            + b.exports["tinycbor"]["include"]
            + b.exports["tinyvg"]["include"]
            + packer_mbedtls_flags
            + [
                f"-I{b.root / 'src/drivers/include'}",
                # Quoted includes only: the kernel's directory also holds its
                # own freestanding <string.h>.
                "-iquote",
                str(b.root / "src/kernel/include"),
            ],
        )
        + host.compile(packer_mbedtls, flags=packer_mbedtls_flags, subdir="obj/packer_mbedtls"),
        # nanosvg and tinyvg call libm, which glibc keeps out of libc.
        libs=["-lm"],
    )
    b.exports["packer"] = packer
    b.alias("make_wasmos_app", packer)

    # The seed every package is signed with, and the public key the kernel
    # checks signatures against (docs/architecture/10-capability-and-policy.md).
    # Without a configured seed, a development one is created once in the build
    # directory and kept, so rebuilds stay signed with the same key.
    def signing_seed(configured, dev_name):
        if configured:
            return Path(configured).expanduser().resolve()
        dev = b.out / "signing" / dev_name
        if not dev.exists():
            dev.parent.mkdir(parents=True, exist_ok=True)
            dev.write_text(os.urandom(32).hex() + "\n")
            dev.chmod(0o600)
        return dev

    # Two keys. The system key signs the build's packages and is the one key
    # compiled into the kernel; its signature alone grants privilege. The app key
    # is for apps that ask for none: it reaches the kernel only through the
    # keyring, like any publisher's key.
    seed = signing_seed(b.cfg.WASMOS_SIGNING_KEY or "", "dev-seed.hex")
    app_seed = signing_seed(b.cfg.WASMOS_APP_SIGNING_KEY or "", "dev-app-seed.hex")
    b.exports["signing.seed"] = seed
    b.exports["signing.app_seed"] = app_seed
    b.command(
        ["wasmos_signing_pubkey.c"],
        [f"./{packer}", "--pubkey-c", seed, "wasmos_signing_pubkey.c"],
        inputs=[seed],
        implicit=[packer],
        description="KEY wasmos_signing_pubkey.c",
    )
    b.exports["signing.pubkey_c"] = b.out / "wasmos_signing_pubkey.c"
    # Both public keys in the keyring directory, as PEM (docs/architecture/10,
    # "Signed Packages").
    for name, key_seed in (("system", seed), ("apps", app_seed)):
        pem = f"signing/{name}.pem"
        b.command(
            [pem],
            [f"./{packer}", "--pubkey-pem", key_seed, pem],
            inputs=[key_seed],
            implicit=[packer],
            description=f"KEY {pem}",
        )
        install(b, f"system/keys/{name}.pem", b.out / pem)

    # Every linker.metadata's [deps] needs-edges must be acyclic: the packer
    # checks the whole set at once.
    manifests = b.glob("src/**/linker.metadata") + b.glob("examples/**/linker.metadata")
    b.command(
        ["deps-check.stamp"],
        [[f"./{packer}", "--check-deps", *manifests], ["touch", "deps-check.stamp"]],
        inputs=manifests,
        implicit=[packer],
        description="CHECK linker.metadata deps",
    )
    b.alias("check-deps", "deps-check.stamp", default=True)

    b.exports["sdk.libdir"] = "wasmos-sdk/sysroot/lib/wasm32-unknown-wasmos"
    b.exports["sdk.archives"] = []
    # warp_aot before scripts/sdk: the SDK packs the system libraries, with
    # their AOT binaries (wasmos_rules.pack reads the warp_aot export).
    b.subdir(
        "src/libc",
        "src/libcbor",
        "src/libsys",
        "src/libvg",
        "src/libtls",
        "src/libz",
        "src/libzstd",
        "src/libbz2",
        "src/liblzma",
        "src/libcompress",
        "src/libterm",
        "src/libui",
        "src/libvector",
        "src/tools/warp_aot",
        "scripts/sdk",
    )
    b.subdir("src/drivers", "src/services", "src/utils")
    b.subdir(
        "examples/c",
        "examples/assemblyscript",
        "examples/rust",
        "examples/go",
        "examples/zig",
    )
    b.subdir("src/kernel", "src/boot", "src/tools/mkfs_wfs")
    b.alias("modules", default=True)
    b.subdir("scripts/system", "tests/unit", "tools/clang_tidy_wasmos")
    quality(b)


# scripts/quality.sh tool variables and the buildgen-tools.json key each reads.
QUALITY_TOOLS = {
    "CLANG_FORMAT": "clang-format",
    "CLANG_TIDY": "clang-tidy",
    "ZIG": "zig",
    "GOFMT": "gofmt",
    "GO": "go",
    "RUSTFMT": "rustfmt",
    "RUSTC": "rustc",
    "CARGO": "cargo",
    "ASC": "asc",
    "BLACK": "black",
    "RUFF": "ruff",
}


def quality(b):
    """fmt / fmt-check / lint / quality: scripts/quality.sh owns the source
    allowlist and the per-language tools; this passes it the tools and the
    compile database this tree resolved."""
    env = {"QUALITY_BUILD_DIR": b.out}
    env.update(
        {var: b.tools[key] for var, key in QUALITY_TOOLS.items() if b.tools.get(key)}
    )
    plugin = b.exports.get("tidy_plugin")
    if plugin:
        env["QUALITY_TIDY_PLUGIN"] = b.out / plugin
    script = ["bash", b.root / "scripts/quality.sh"]
    # Generated files sources #embed (wasmos_rules.guest): clang-tidy compiles
    # those sources and needs them to exist.
    lint_deps = ([plugin] if plugin else []) + list(b.exports.get("lint.inputs", []))
    # clippy reads the Cargo crates' crates.io dependencies from the vendor
    # set, offline. A tree with RUST_ENABLE off builds no Cargo crate, and
    # scripts/cargo_quality.py skips them there, so its gates need neither
    # cargo nor the network.
    if b.cfg.RUST_ENABLE:
        lint_deps.append(cargo_vendor(b))
        env["CARGO_VENDOR_DIR"] = cargo_vendor_link(b)
    b.run_target(
        "fmt", script + ["format"], env=env, description="quality: format in place"
    )
    b.run_target(
        "fmt-check",
        script + ["format", "--check"],
        env=env,
        description="quality: check formatting",
    )
    b.run_target(
        "lint", script + ["lint"], deps=lint_deps, env=env, description="quality: lint"
    )
    b.run_target(
        "quality",
        [script + ["format"], script + ["lint"]],
        deps=lint_deps,
        env=env,
        description="quality: format then lint",
    )
