"""libvector: Vello's CPU renderer (vello_cpu, from crates.io) behind the C API
of wasmos/libvector.h, a Rust crate built into the shared library
libvector.wlp and nothing else (docs/architecture/41-dynamic-libraries.md).

There is no libvector.a: the library links its own copy of Rust's core and
alloc and its global allocator, which a statically linked Rust module would
carry a second time. cargo_wasm_module (scripts/buildgen/wasmos_rules.py) builds
it with the pinned Rust release, offline, from the vendored crates."""

from wasmos_rules import cargo_wasm_module, install

CONFIG = "WASMOS_LIB_VECTOR"


def build(b):
    if not b.cfg.WASMOS_LIB_VECTOR:
        # Switched off this runs against a scratch graph (CONFIG); the
        # package scripts/sdk/BUILD.py would have installed is reported off,
        # so the ESP drops it and tests that need it skip.
        install(b, "system/lib/libvector.wlp", None)
        return
    libdir = b.exports["sdk.libdir"]
    # wasmos/libvector.h is what a consumer compiles against
    # (scripts/sdk_stage.py).
    b.exports.setdefault("sdk.include_dirs", []).append(b.src("include"))
    b.exports["libvector"] = {"include": [f"-I{b.src('include')}"]}

    # The module a -pie consumer links against (-lvector) is the library
    # itself, NEEDING libc.wlp, whose malloc the crate's global allocator
    # calls; scripts/sdk/BUILD.py packs it (sdk.libraries).
    libc_wlp = b.exports["sdk.libc_wlp"]
    module = cargo_wasm_module(b, b.dir, f"{libdir}/libvector.wlp", libs=[libc_wlp])
    b.exports["sdk.archives"].append(module)
    b.exports.setdefault("sdk.libraries", []).append(
        ("libvector", module, b.src("lib.metadata"))
    )
