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
        install(c, "apps/hello_as.wap", wap)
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
