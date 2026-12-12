"""Rust example guest modules."""

from wasmos_rules import guest, install


def build(b):
    # Each item's Kconfig switch is beside it (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_HELLO_RUST") as c:
        wap = guest(c, "hello_rust", [c.src("hello/hello_rust.rs")], lang="rust")
        install(c, "apps/hello_rust.wap", wap)
    with b.component("WASMOS_APP_TETRIS") as c:
        wap = guest(
            c,
            "tetris",
            [c.src("tetris/tetris.rs"), c.src("tetris/net_shim.c")],
            manifest=c.src("tetris/linker.metadata"),
            lang="rust",
        )
        install(c, "apps/tetris.wap", wap)
