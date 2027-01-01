"""Go example guest modules."""

from wasmos_rules import guest, install


def build(b):
    # The item's Kconfig switch is beside it (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_HELLO_GO") as c:
        wap = guest(c, "hello_go", [c.src("hello/hello_go.go")], lang="go")
        install(c, "/examples/hello/hello_go.wap", wap)
    with b.component("WASMOS_PROBE_DYLINK_GO") as c:
        # A fixed-layout main module that takes libc.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "dylink_go",
            [c.src("dylink_go/dylink_go.go")],
            manifest=c.src("dylink_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/dylink_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBTLS_GO") as c:
        # A fixed-layout main module that takes crypto from libtls.wlp, a
        # native-backed library (docs/architecture/41-dynamic-libraries.md,
        # "Native-Backed Libraries").
        wap = guest(
            c,
            "libtls_go",
            [c.src("libtls_go/libtls_go.go")],
            manifest=c.src("libtls_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/libtls_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBZ_GO") as c:
        # A fixed-layout main module that compresses with libz.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libz_go",
            [c.src("libz_go/libz_go.go")],
            manifest=c.src("libz_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/libz_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBZSTD_GO") as c:
        # A fixed-layout main module that compresses with libzstd.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libzstd_go",
            [c.src("libzstd_go/libzstd_go.go")],
            manifest=c.src("libzstd_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/libzstd_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBBZ2_GO") as c:
        # A fixed-layout main module that compresses with libbz2.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libbz2_go",
            [c.src("libbz2_go/libbz2_go.go")],
            manifest=c.src("libbz2_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/libbz2_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBLZMA_GO") as c:
        # A fixed-layout main module that compresses with liblzma.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "liblzma_go",
            [c.src("liblzma_go/liblzma_go.go")],
            manifest=c.src("liblzma_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/liblzma_go.wap", wap)
    with b.component("WASMOS_PROBE_LIBCOMPRESS_GO") as c:
        # A fixed-layout main module that compresses and writes and reads a
        # zip archive with libcompress.wlp, which brings the codec libraries
        # it needs (docs/architecture/41-dynamic-libraries.md, "Consumers in
        # Other Languages").
        wap = guest(
            c,
            "libcompress_go",
            [c.src("libcompress_go/libcompress_go.go")],
            manifest=c.src("libcompress_go/linker.metadata"),
            lang="go",
        )
        install(c, "/examples/probes/libcompress_go.wap", wap)
