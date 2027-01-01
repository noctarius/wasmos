"""Assemblyscript example guest modules."""

from wasmos_rules import guest, install


def build(b):
    # Each item's Kconfig switch is beside it (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_HELLO_AS") as c:
        wap = guest(
            c,
            "hello_as",
            [c.src("hello/app.ts")],
            manifest=c.src("hello/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/hello/hello_as.wap", wap)
    with b.component("WASMOS_APP_MINESWEEPER") as c:
        wap = guest(
            c,
            "minesweeper",
            [
                c.src("minesweeper/app.ts"),
                c.root / "src/libui/assemblyscript/libui.ts",
            ],
            manifest=c.src("minesweeper/linker.metadata"),
            lang="as",
        )
        install(c, "apps/minesweeper.wap", wap)
    with b.component("WASMOS_PROBE_DYLINK_AS") as c:
        # A fixed-layout main module that takes libc.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "dylink_as",
            [c.src("dylink_as/app.ts")],
            manifest=c.src("dylink_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/dylink_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBTLS_AS") as c:
        # A fixed-layout main module that takes crypto from libtls.wlp, a
        # native-backed library (docs/architecture/41-dynamic-libraries.md,
        # "Native-Backed Libraries").
        wap = guest(
            c,
            "libtls_as",
            [c.src("libtls_as/app.ts")],
            manifest=c.src("libtls_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/libtls_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBZ_AS") as c:
        # A fixed-layout main module that compresses with libz.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libz_as",
            [c.src("libz_as/app.ts")],
            manifest=c.src("libz_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/libz_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBZSTD_AS") as c:
        # A fixed-layout main module that compresses with libzstd.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libzstd_as",
            [c.src("libzstd_as/app.ts")],
            manifest=c.src("libzstd_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/libzstd_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBBZ2_AS") as c:
        # A fixed-layout main module that compresses with libbz2.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "libbz2_as",
            [c.src("libbz2_as/app.ts")],
            manifest=c.src("libbz2_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/libbz2_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBLZMA_AS") as c:
        # A fixed-layout main module that compresses with liblzma.wlp
        # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
        # Languages").
        wap = guest(
            c,
            "liblzma_as",
            [c.src("liblzma_as/app.ts")],
            manifest=c.src("liblzma_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/liblzma_as.wap", wap)
    with b.component("WASMOS_PROBE_LIBCOMPRESS_AS") as c:
        # A fixed-layout main module that compresses and writes and reads a
        # zip archive with libcompress.wlp, which brings the codec libraries
        # it needs (docs/architecture/41-dynamic-libraries.md, "Consumers in
        # Other Languages").
        wap = guest(
            c,
            "libcompress_as",
            [c.src("libcompress_as/app.ts")],
            manifest=c.src("libcompress_as/linker.metadata"),
            lang="as",
        )
        install(c, "/examples/probes/libcompress_as.wap", wap)
