"""ps: system utility guest module."""

from wasmos_rules import guest, install


def build(b):
    wap = guest(b, "ps", [b.src("ps.zig"), b.src("human.zig")], lang="zig")
    install(b, "system/utils/ps.wap", wap)
