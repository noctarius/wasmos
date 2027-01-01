"""Zig example guest modules."""

import coroutines_sources
import libsys_sources
from wasmos_rules import guest, install


def build(b):
    # Each item's Kconfig switch is beside it (examples/Kconfig).
    for symbol, item in (
        ("WASMOS_APP_CALCULATOR", _calculator),
        ("WASMOS_EXAMPLE_HELLO_ZIG", _hello),
        ("WASMOS_PROBE_WINDOW_PARENT", _window_parent),
        ("WASMOS_PROBE_SYSTEM_MODAL", _system_modal),
        ("WASMOS_PROBE_FILECHOOSER_PROBE", _filechooser_probe),
        ("WASMOS_PROBE_DYLINK_ZIG", _dylink_zig),
        ("WASMOS_PROBE_LIBTLS_ZIG", _libtls_zig),
        ("WASMOS_PROBE_LIBZ_ZIG", _libz_zig),
        ("WASMOS_PROBE_LIBZSTD_ZIG", _libzstd_zig),
        ("WASMOS_PROBE_LIBBZ2_ZIG", _libbz2_zig),
        ("WASMOS_PROBE_LIBLZMA_ZIG", _liblzma_zig),
        ("WASMOS_PROBE_LIBCOMPRESS_ZIG", _libcompress_zig),
    ):
        with b.component(symbol) as c:
            item(c)


def _calculator(b):
    wap = guest(
        b,
        "calculator",
        [
            b.src("calculator/calculator.zig"),
            *libsys_sources.wasm_runtime(b.root),
            b.root / "src/libui/zig/libui.zig",
            b.root / "src/libui/zig/libui_shim.c",
            *b.exports["libui.sources"],
        ],
        manifest=b.src("calculator/linker.metadata"),
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "apps/calculator.wap", wap)


def _window_parent(b):
    wap = guest(
        b,
        "window_parent",
        [
            b.src("window_parent/window_parent.zig"),
            b.root / "src/libc/zig/driver.zig",
            *libsys_sources.wasm_runtime(b.root),
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        manifest=b.src("window_parent/linker.metadata"),
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "/examples/probes/window_parent.wap", wap)


def _system_modal(b):
    # One source, two packages: the same steps with and without
    # system.control, which GFX_WINDOW_FLAG_SYSTEM_MODAL requires.
    for name, manifest in (
        ("system_modal", "system_modal/linker.metadata"),
        ("system_modal_unprivileged", "system_modal/unprivileged.metadata"),
    ):
        wap = guest(
            b,
            name,
            [
                b.src("system_modal/system_modal.zig"),
                b.root / "src/libc/zig/driver.zig",
                *libsys_sources.wasm_runtime(b.root),
                b.root / "abi/generated/zig/wasmos_imports.zig",
                b.root / "abi/generated/zig/wasmos_opcodes.zig",
                b.root / "abi/generated/zig/wasmos_status.zig",
                b.root / "abi/generated/zig/wasmos_constants.zig",
            ],
            manifest=b.src(manifest),
            flags=[coroutines_sources.WASM_DEFINE],
            lang="zig",
        )
        install(b, f"/examples/probes/{name}.wap", wap)


def _filechooser_probe(b):
    wap = guest(
        b,
        "filechooser_probe",
        [
            b.src("filechooser_probe/filechooser_probe.zig"),
            b.root / "src/libc/zig/driver.zig",
            b.root / "src/libc/zig/filechooser.zig",
            *libsys_sources.wasm_runtime(b.root),
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
            b.root / "abi/generated/zig/wasmos_constants.zig",
        ],
        manifest=b.src("filechooser_probe/linker.metadata"),
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "/examples/probes/filechooser_probe.wap", wap)


def _hello(b):
    wap = guest(
        b,
        "hello_zig",
        [
            b.src("hello/hello_zig.zig"),
            *libsys_sources.wasm_runtime(b.root),
            # The fs layer its file calls go through, and the C heap that
            # layer allocates from: c_alloc_shim.c serves it from the Zig
            # allocator driver.zig exports.
            *libsys_sources.wasm_fs(b.root),
            b.root / "src/libc/zig/c_alloc_shim.c",
            b.root / "src/libc/zig/driver.zig",
            b.root / "abi/generated/zig/wasmos_imports.zig",
            b.root / "abi/generated/zig/wasmos_opcodes.zig",
            b.root / "abi/generated/zig/wasmos_status.zig",
        ],
        flags=[coroutines_sources.WASM_DEFINE],
        lang="zig",
    )
    install(b, "/examples/hello/hello_zig.wap", wap)


def _dylink_zig(b):
    # A fixed-layout main module that takes libc.wlp
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "dylink_zig",
        [b.src("dylink_zig/dylink_zig.zig")],
        manifest=b.src("dylink_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/dylink_zig.wap", wap)


def _libtls_zig(b):
    # A fixed-layout main module that takes crypto from libtls.wlp, a
    # native-backed library (docs/architecture/41-dynamic-libraries.md,
    # "Native-Backed Libraries").
    wap = guest(
        b,
        "libtls_zig",
        [b.src("libtls_zig/libtls_zig.zig")],
        manifest=b.src("libtls_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/libtls_zig.wap", wap)


def _libz_zig(b):
    # A fixed-layout main module that compresses with libz.wlp
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "libz_zig",
        [b.src("libz_zig/libz_zig.zig")],
        manifest=b.src("libz_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/libz_zig.wap", wap)


def _libzstd_zig(b):
    # A fixed-layout main module that compresses with libzstd.wlp
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "libzstd_zig",
        [b.src("libzstd_zig/libzstd_zig.zig")],
        manifest=b.src("libzstd_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/libzstd_zig.wap", wap)


def _libbz2_zig(b):
    # A fixed-layout main module that compresses with libbz2.wlp
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "libbz2_zig",
        [b.src("libbz2_zig/libbz2_zig.zig")],
        manifest=b.src("libbz2_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/libbz2_zig.wap", wap)


def _liblzma_zig(b):
    # A fixed-layout main module that compresses with liblzma.wlp
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "liblzma_zig",
        [b.src("liblzma_zig/liblzma_zig.zig")],
        manifest=b.src("liblzma_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/liblzma_zig.wap", wap)


def _libcompress_zig(b):
    # A fixed-layout main module that compresses and writes and reads a zip
    # archive with libcompress.wlp, which brings the codec libraries it needs
    # (docs/architecture/41-dynamic-libraries.md, "Consumers in Other
    # Languages").
    wap = guest(
        b,
        "libcompress_zig",
        [b.src("libcompress_zig/libcompress_zig.zig")],
        manifest=b.src("libcompress_zig/linker.metadata"),
        lang="zig",
    )
    install(b, "/examples/probes/libcompress_zig.wap", wap)
