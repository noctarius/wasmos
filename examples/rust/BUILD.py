"""Rust example guest modules."""

from wasmos_rules import cargo_wasm_module, guest, install, library_stub, pack


def build(b):
    # Each item's Kconfig switch is beside it (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_HELLO_RUST") as c:
        wap = guest(c, "hello_rust", [c.src("hello/hello_rust.rs")], lang="rust")
        install(c, "/examples/hello/hello_rust.wap", wap)
    with b.component("WASMOS_APP_TETRIS") as c:
        wap = guest(
            c,
            "tetris",
            [c.src("tetris/tetris.rs"), c.src("tetris/net_shim.c")],
            manifest=c.src("tetris/linker.metadata"),
            lang="rust",
        )
        install(c, "apps/tetris.wap", wap)
    with b.component("WASMOS_PROBE_DYLINK_RUST") as c:
        # A fixed-layout main module that takes libc.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "dylink_rust",
            [c.src("dylink_rust/dylink_rust.rs")],
            manifest=c.src("dylink_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/dylink_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBTLS_RUST") as c:
        # A fixed-layout main module that takes crypto from libtls.wlp, a
        # native-backed library (docs/architecture/41-dynamic-libraries.md,
        # "Native-Backed Libraries").
        wap = guest(
            c,
            "libtls_rust",
            [c.src("libtls_rust/libtls_rust.rs")],
            manifest=c.src("libtls_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/libtls_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBZ_RUST") as c:
        # A fixed-layout main module that compresses with libz.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libz_rust",
            [c.src("libz_rust/libz_rust.rs")],
            manifest=c.src("libz_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/libz_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBZSTD_RUST") as c:
        # A fixed-layout main module that compresses with libzstd.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libzstd_rust",
            [c.src("libzstd_rust/libzstd_rust.rs")],
            manifest=c.src("libzstd_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/libzstd_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBBZ2_RUST") as c:
        # A fixed-layout main module that compresses with libbz2.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libbz2_rust",
            [c.src("libbz2_rust/libbz2_rust.rs")],
            manifest=c.src("libbz2_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/libbz2_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBLZMA_RUST") as c:
        # A fixed-layout main module that compresses with liblzma.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "liblzma_rust",
            [c.src("liblzma_rust/liblzma_rust.rs")],
            manifest=c.src("liblzma_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/liblzma_rust.wap", wap)
    with b.component("WASMOS_PROBE_LIBCOMPRESS_RUST") as c:
        # A fixed-layout main module that compresses and writes and reads a
        # zip archive with libcompress.wlp, which brings the codec libraries
        # it needs (docs/architecture/41-dynamic-libraries.md, "Consumers in
        # Other Languages").
        wap = guest(
            c,
            "libcompress_rust",
            [c.src("libcompress_rust/libcompress_rust.rs")],
            manifest=c.src("libcompress_rust/linker.metadata"),
            lang="rust",
        )
        install(c, "/examples/probes/libcompress_rust.wap", wap)
    with b.component("WASMOS_PROBE_RUST_WLP") as c:
        # A library written in Rust, staged in the examples volume's library
        # directory the loader searches (/examples/lib, doc 41 "Naming and
        # Search"), and C main modules that load it: a fixed-layout
        # one whose manifest names it and a position-independent one linked
        # against it (docs/architecture/41-dynamic-libraries.md).
        libc_wlp = c.exports["sdk.libc_wlp"]
        module = cargo_wasm_module(
            c, c.src("rust_wlp"), library_stub("librustwlp"), libs=[libc_wlp]
        )
        wlp = pack(c, "librustwlp", module, c.src("rust_wlp/lib.metadata"), ext="wlp")
        install(c, "/examples/lib/librustwlp.wlp", wlp)
        probe = c.src("rust_wlp/rust_wlp_probe.c")
        wap = guest(
            c, "rust_wlp_probe", [probe], manifest=c.src("rust_wlp/linker.metadata")
        )
        pie = guest(
            c,
            "rust_wlp_pie",
            [probe],
            manifest=c.src("rust_wlp/pie.metadata"),
            flags=['-DRUST_WLP_NAME="rust_wlp_pie"'],
            libs=[library_stub("librustwlp")],
            pie=True,
        )
        install(c, "/examples/probes/rust_wlp_probe.wap", wap)
        install(c, "/examples/probes/rust_wlp_pie.wap", pie)
