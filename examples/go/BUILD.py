"""Go example guest modules."""

from wasmos_rules import guest, install


def build(b):
    # The item's Kconfig switch is beside it (examples/Kconfig).
    with b.component("WASMOS_EXAMPLE_HELLO_GO") as c:
        wap = guest(c, "hello_go", [c.src("hello/hello_go.go")], lang="go")
        install(c, "apps/hello_go.wap", wap)
